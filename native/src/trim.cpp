#include "common.h"
#include <string_view>

namespace hr {

struct SwsDelete {
    void operator()(SwsContext* p) const {
        if (p) sws_freeContext(p);
    }
};
using Sws = std::unique_ptr<SwsContext, SwsDelete>;

// The H.264 encoder for a re-encoded cut: the first GPU encoder that opens on this machine, so it does not load the
// CPU, else libx264. Every candidate takes system-memory frames; no D3D11 device is needed.
// Quality targets the given bitrate, capped at 1.5x, with an IDR on the first frame.
// A strict encoder never goes above the bitrate (and libx264 follows it instead of a quality target), so a file made
// for a size limit stays under it.
static Codec open_h264_encoder(const AVCodecContext* dec, const AVStream* source, int64_t bitrate, int width, int height, bool strict = false) {
    struct Candidate { const char* name; AVPixelFormat format; std::vector<std::pair<const char*, const char*>> options; };
    const Candidate candidates[] = {
        {"h264_nvenc", AV_PIX_FMT_NV12, {{"preset", "p5"}, {"tune", "hq"}, {"rc", "vbr"}, {"forced-idr", "1"}}},
        {"h264_amf", AV_PIX_FMT_NV12, {{"usage", "transcoding"}, {"quality", "quality"}, {"rc", "vbr_peak"}, {"forced_idr", "1"}}},
        {"h264_qsv", AV_PIX_FMT_NV12, {{"preset", "medium"}, {"forced_idr", "1"}}},
        {"libx264", AV_PIX_FMT_YUV420P, {{"preset", "veryfast"}, {"crf", "20"}}},
    };
    AVRational fps = source->avg_frame_rate.num > 0 ? source->avg_frame_rate : source->r_frame_rate;
    if (fps.num <= 0 || fps.den <= 0) fps = AVRational{30, 1};
    std::string tried;
    for (const auto& candidate : candidates) {
        const AVCodec* encoder = avcodec_find_encoder_by_name(candidate.name);
        if (!encoder) continue;
        Codec enc(avcodec_alloc_context3(encoder));
        if (!enc) throw std::bad_alloc();
        enc->width = width & ~1;
        enc->height = height & ~1;
        enc->pix_fmt = candidate.format;
        enc->framerate = fps;
        // Source time base keeps variable-frame-rate capture timing intact.
        enc->time_base = source->time_base;
        enc->max_b_frames = 0;
        enc->gop_size = (fps.num / fps.den > 0) ? (fps.num / fps.den) : 30;
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | AV_CODEC_FLAG_CLOSED_GOP;
        // libx264 is driven by CRF with a VBV cap; the GPU encoders by an average bitrate with the same cap.
        if (strict || candidate.format != AV_PIX_FMT_YUV420P) enc->bit_rate = bitrate;
        enc->rc_max_rate = strict ? bitrate : bitrate * 3 / 2;
        enc->rc_buffer_size = static_cast<int>(std::min<int64_t>(strict ? bitrate * 2 : bitrate * 3, INT32_MAX));
        enc->color_range = dec->color_range;
        enc->colorspace = dec->colorspace;
        enc->color_primaries = dec->color_primaries;
        enc->color_trc = dec->color_trc;
        enc->sample_aspect_ratio = dec->sample_aspect_ratio;
        AVDictionary* options = nullptr;
        for (const auto& [key, value] : candidate.options) {
            if (strict && std::string_view(key) == "crf") continue; // The bitrate rules instead of a quality target.
            av_dict_set(&options, key, value, 0);
        }
        int result = avcodec_open2(enc.get(), encoder, &options);
        av_dict_free(&options);
        if (result >= 0) {
            ffmpeg_detail.clear(); // A skipped candidate's message ("Cannot load nvcuda.dll") must not tag later errors.
            return enc;
        }
        tried += std::string(tried.empty() ? "" : ", ") + candidate.name;
    }
    throw std::runtime_error("No H.264 encoder could be opened for re-encoding (tried: " + tried + ").");
}

// A frame-accurate trim keeps the source's picture and quality: its visible size (padding the container crops away is
// not re-encoded into the clip) at about its bitrate.
static Codec open_trim_encoder(const AVCodecContext* dec, const AVStream* source, int64_t container_bitrate, const Crop& crop) {
    int64_t bitrate = source->codecpar->bit_rate > 0 ? source->codecpar->bit_rate
        : container_bitrate > 0 ? container_bitrate : 6'000'000;
    return open_h264_encoder(dec, source, bitrate, cropped_width(crop, dec->width), cropped_height(crop, dec->height));
}

// Keeps DTS strictly increasing per output stream and PTS >= DTS, then interleaves the packet.
static void write_monotonic(AVFormatContext* output, AVPacket* packet, std::vector<int64_t>& last_dts, const char* operation) {
    auto& last = last_dts[packet->stream_index];
    if (last != AV_NOPTS_VALUE && packet->dts <= last) packet->dts = last + 1;
    if (packet->pts < packet->dts) packet->pts = packet->dts;
    last = packet->dts;
    avcheck(av_interleaved_write_frame(output, packet), operation);
}

struct TrimOutputGuard {
    AVFormatContext* format = nullptr;
    std::wstring path;
    bool committed = false;

    explicit TrimOutputGuard(std::wstring p) : path(std::move(p)) {}
    ~TrimOutputGuard() {
        if (format) {
            if (format->pb) avio_closep(&format->pb);
            avformat_free_context(format);
            format = nullptr;
        }
        if (!committed && !path.empty()) {
            _wremove(path.c_str());
        }
    }
};

void trim(const wchar_t* source_path, const wchar_t* target_path,
          double start_seconds, double end_seconds, bool accurate,
          hr_trim_progress_callback progress_cb, void* user) {
    if (!source_path || !target_path || source_path[0] == L'\0' || target_path[0] == L'\0') {
        throw std::runtime_error("Missing source or target path.");
    }
    if (_wcsicmp(source_path, target_path) == 0) {
        throw std::runtime_error("Destination path cannot be identical to source path.");
    }
    if (!std::isfinite(start_seconds) || !std::isfinite(end_seconds)) {
        throw std::runtime_error("Trim boundaries must be finite.");
    }
    if (start_seconds < 0.0) start_seconds = 0.0;
    if (end_seconds <= start_seconds) {
        throw std::runtime_error("End time must strictly exceed start time.");
    }
    if (end_seconds - start_seconds < 0.1) {
        throw std::runtime_error("Clip duration is too short (minimum 0.1s).");
    }

    struct InputContext {
        AVFormatContext* format = nullptr;
        ~InputContext() {
            if (format) avformat_close_input(&format);
        }
    } input;

    std::string in_file = utf8(source_path);
    avcheck(avformat_open_input(&input.format, in_file.c_str(), nullptr, nullptr), "Open source media for trim");
    avcheck(avformat_find_stream_info(input.format, nullptr), "Read stream info for trim");

    int video_idx = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_idx < 0) {
        throw std::runtime_error("No video stream found in source media.");
    }

    AVStream* in_vst = input.format->streams[video_idx];
    int64_t start_us = static_cast<int64_t>(start_seconds * 1'000'000.0);
    int64_t end_us = static_cast<int64_t>(end_seconds * 1'000'000.0);
    int64_t target_pts = static_cast<int64_t>(start_seconds / av_q2d(in_vst->time_base));

    // Estimate single frame duration in microseconds
    int64_t frame_dur_us = 33333; // Fallback ~30fps
    if (in_vst->avg_frame_rate.num > 0 && in_vst->avg_frame_rate.den > 0) {
        frame_dur_us = av_rescale_q(1, av_inv_q(in_vst->avg_frame_rate), microseconds);
    } else if (in_vst->r_frame_rate.num > 0 && in_vst->r_frame_rate.den > 0) {
        frame_dur_us = av_rescale_q(1, av_inv_q(in_vst->r_frame_rate), microseconds);
    }
    if (frame_dur_us <= 0) frame_dur_us = 33333;

    // Determine whether frame-accurate re-encoding is required.
    // When accurate == true or cutting at a non-keyframe, frame-accurate re-encoding is performed.
    bool need_reencode = accurate;
    if (!need_reencode) {
        if (start_seconds <= 0.05) {
            need_reencode = false; // Starts at origin 0.0s
        } else {
            bool is_keyframe_aligned = false;
            int entries_count = avformat_index_get_entries_count(in_vst);
            if (entries_count > 0) {
                const AVIndexEntry* entry_bw = avformat_index_get_entry_from_timestamp(in_vst, target_pts, AVSEEK_FLAG_BACKWARD);
                if (entry_bw && (entry_bw->flags & AVINDEX_KEYFRAME)) {
                    int64_t entry_pts_us = av_rescale_q(entry_bw->timestamp, in_vst->time_base, microseconds);
                    if (std::abs(entry_pts_us - start_us) <= frame_dur_us / 2) {
                        is_keyframe_aligned = true;
                    }
                }
                if (!is_keyframe_aligned) {
                    const AVIndexEntry* entry_fw = avformat_index_get_entry_from_timestamp(in_vst, target_pts, 0);
                    if (entry_fw && (entry_fw->flags & AVINDEX_KEYFRAME)) {
                        int64_t entry_pts_us = av_rescale_q(entry_fw->timestamp, in_vst->time_base, microseconds);
                        if (std::abs(entry_pts_us - start_us) <= frame_dur_us / 2) {
                            is_keyframe_aligned = true;
                        }
                    }
                }
            } else {
                // Probe nearest preceding keyframe via demuxer seek
                if (av_seek_frame(input.format, video_idx, target_pts, AVSEEK_FLAG_BACKWARD) >= 0) {
                    auto probe_pkt = make_packet();
                    while (av_read_frame(input.format, probe_pkt.get()) >= 0) {
                        if (probe_pkt->stream_index == video_idx && (probe_pkt->flags & AV_PKT_FLAG_KEY)) {
                            int64_t pts = probe_pkt->pts != AV_NOPTS_VALUE ? probe_pkt->pts : probe_pkt->dts;
                            int64_t pkt_pts_us = av_rescale_q(pts, in_vst->time_base, microseconds);
                            if (std::abs(pkt_pts_us - start_us) <= frame_dur_us / 2) {
                                is_keyframe_aligned = true;
                            }
                            break;
                        }
                        av_packet_unref(probe_pkt.get());
                    }
                }
            }
            if (!is_keyframe_aligned) {
                need_reencode = true;
            }
        }
    }

    Codec dec_ctx;
    Codec enc_ctx;
    const Crop crop = container_crop(in_vst->codecpar);
    if (need_reencode) {
        const AVCodec* decoder = avcodec_find_decoder(in_vst->codecpar->codec_id);
        if (!decoder) {
            throw std::runtime_error("Unsupported video codec for decode in trim.");
        }
        dec_ctx = Codec(avcodec_alloc_context3(decoder));
        if (!dec_ctx) throw std::bad_alloc();
        avcheck(avcodec_parameters_to_context(dec_ctx.get(), in_vst->codecpar), "Configure video decoder parameters");
        dec_ctx->thread_count = 0; // Let FFmpeg pick the thread count for this machine.
        avcheck(avcodec_open2(dec_ctx.get(), decoder, nullptr), "Open video decoder for trim");
        enc_ctx = open_trim_encoder(dec_ctx.get(), in_vst, input.format->bit_rate, crop);
    }

    TrimOutputGuard output(target_path);
    std::string out_file = utf8(target_path);
    avcheck(avformat_alloc_output_context2(&output.format, nullptr, "mp4", out_file.c_str()), "Allocate trim output context");
    if (!output.format) throw std::bad_alloc();

    std::vector<int> stream_map(input.format->nb_streams, -1);
    int active_audio_streams = 0;

    for (unsigned int i = 0; i < input.format->nb_streams; ++i) {
        AVStream* in_st = input.format->streams[i];
        if (in_st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
            in_st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }

        AVStream* out_st = avformat_new_stream(output.format, nullptr);
        if (!out_st) throw std::bad_alloc();

        if (i == static_cast<unsigned int>(video_idx) && need_reencode) {
            avcheck(avcodec_parameters_from_context(out_st->codecpar, enc_ctx.get()), "Copy trim encoder parameters to output stream");
            out_st->codecpar->codec_tag = 0;
            out_st->time_base = enc_ctx->time_base;
            out_st->avg_frame_rate = enc_ctx->framerate;
            out_st->r_frame_rate = enc_ctx->framerate;
        } else {
            avcheck(avcodec_parameters_copy(out_st->codecpar, in_st->codecpar), "Copy stream codec parameters");
            out_st->codecpar->codec_tag = 0;
            if (out_st->codecpar->codec_id == AV_CODEC_ID_HEVC) {
                out_st->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
            }
            out_st->time_base = in_st->time_base;
            out_st->avg_frame_rate = in_st->avg_frame_rate;
            out_st->r_frame_rate = in_st->r_frame_rate;
        }

        out_st->disposition = in_st->disposition;
        av_dict_copy(&out_st->metadata, in_st->metadata, 0);

        if (in_st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            active_audio_streams++;
        }

        stream_map[i] = out_st->index;
    }

    avcheck(avio_open(&output.format->pb, out_file.c_str(), AVIO_FLAG_WRITE), "Open trim output file");
    AVDictionary* options = nullptr;
    av_dict_set(&options, "movflags", "+faststart", 0);
    int res = avformat_write_header(output.format, &options);
    av_dict_free(&options);
    avcheck(res, "Write trim MP4 header");

    // Seek backward to preceding keyframe
    if (start_seconds > 0.05) {
        int seek_res = av_seek_frame(input.format, video_idx, target_pts, AVSEEK_FLAG_BACKWARD);
        if (seek_res < 0) {
            av_seek_frame(input.format, video_idx, 0, AVSEEK_FLAG_BACKWARD);
        }
    } else {
        av_seek_frame(input.format, video_idx, 0, AVSEEK_FLAG_BACKWARD);
    }

    int64_t origin_us = AV_NOPTS_VALUE;
    std::vector<int64_t> last_dts(output.format->nb_streams, AV_NOPTS_VALUE);
    std::vector<bool> audio_done(input.format->nb_streams, false);
    int completed_audio_streams = 0;
    bool video_started = false;
    bool video_done = false;
    bool video_flushed = false;
    int64_t last_encoded_pts = AV_NOPTS_VALUE;

    struct QueuedAudioPacket {
        Packet pkt;
        int in_idx;
        int64_t pts_us;
        int64_t dts_us;
    };
    std::deque<QueuedAudioPacket> audio_queue;
    Sws sws_ctx;
    Frame converted_frame; // Pixel-format conversion target, allocated once per output size.

    auto packet = make_packet();
    auto dec_frame = make_frame();
    auto enc_pkt = make_packet();

    double trim_duration = end_seconds - start_seconds;
    if (trim_duration < 0.1) trim_duration = 0.1;
    int packet_counter = 0;

    auto write_audio_packet = [&](AVPacket* pkt, int in_stream_idx, int64_t pts_us, int64_t dts_us) {
        if (pts_us < origin_us) {
            return; // Discard audio packet preceding origin_us (privacy leak prevention)
        }
        if (pts_us > end_us) {
            if (!audio_done[in_stream_idx]) {
                audio_done[in_stream_idx] = true;
                completed_audio_streams++;
            }
            return;
        }

        int out_stream_idx = stream_map[in_stream_idx];
        AVStream* in_stream = input.format->streams[in_stream_idx];
        AVStream* out_stream = output.format->streams[out_stream_idx];

        int64_t rel_pts_us = pts_us - origin_us;
        int64_t rel_dts_us = dts_us >= origin_us ? (dts_us - origin_us) : rel_pts_us;

        pkt->pts = av_rescale_q(rel_pts_us, microseconds, out_stream->time_base);
        pkt->dts = av_rescale_q(rel_dts_us, microseconds, out_stream->time_base);
        if (pkt->duration > 0) {
            pkt->duration = av_rescale_q(pkt->duration, in_stream->time_base, out_stream->time_base);
        }
        pkt->pos = -1;
        pkt->stream_index = out_stream_idx;
        write_monotonic(output.format, pkt, last_dts, "Write remuxed audio packet");
    };

    auto report_progress = [&](int64_t rel_pts_us) {
        if (!progress_cb || ++packet_counter % 10 != 0) return;
        double prog = std::clamp(static_cast<double>(rel_pts_us) / 1'000'000.0 / trim_duration, 0.0, 0.99);
        if (progress_cb(user, prog) != 0) throw std::runtime_error("Trim cancelled by the user.");
    };

    // Moves every packet the encoder has ready into the output. av_packet_rescale_ts converts duration too.
    auto drain_encoder = [&](const char* operation, int64_t rel_pts_us) {
        int out_v_idx = stream_map[video_idx];
        AVStream* out_v_st = output.format->streams[out_v_idx];
        while (avcodec_receive_packet(enc_ctx.get(), enc_pkt.get()) == 0) {
            enc_pkt->stream_index = out_v_idx;
            av_packet_rescale_ts(enc_pkt.get(), enc_ctx->time_base, out_v_st->time_base);
            enc_pkt->pos = -1;
            write_monotonic(output.format, enc_pkt.get(), last_dts, operation);
            av_packet_unref(enc_pkt.get());
            if (rel_pts_us >= 0) report_progress(rel_pts_us);
        }
    };

    auto flush_audio_queue = [&]() {
        while (!audio_queue.empty()) {
            auto& q = audio_queue.front();
            write_audio_packet(q.pkt.get(), q.in_idx, q.pts_us, q.dts_us);
            audio_queue.pop_front();
        }
    };

    auto flush_encoder = [&]() {
        if (!video_flushed && need_reencode && enc_ctx) {
            video_flushed = true;
            avcodec_send_frame(enc_ctx.get(), nullptr);
            drain_encoder("Write flushed trim video packet", -1);
        }
    };

    auto encode_video_frame = [&](AVFrame* frame) {
        int64_t frame_pts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
        if (frame_pts == AV_NOPTS_VALUE) return;
        int64_t frame_pts_us = av_rescale_q(frame_pts, in_vst->time_base, microseconds);

        if (!video_started) {
            if (frame_pts_us < start_us) {
                return; // Discard pre-roll video frame
            }
            video_started = true;
            origin_us = frame_pts_us;
            flush_audio_queue();
        }

        if (frame_pts_us > end_us) {
            video_done = true;
            return;
        }

        apply_crop(frame, crop);
        AVFrame* frame_to_send = frame;
        if (frame->format != enc_ctx->pix_fmt ||
            frame->width != enc_ctx->width ||
            frame->height != enc_ctx->height) {
            sws_ctx.reset(sws_getCachedContext(
                sws_ctx.release(),
                frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                enc_ctx->width, enc_ctx->height, enc_ctx->pix_fmt,
                SWS_BILINEAR, nullptr, nullptr, nullptr));
            if (!sws_ctx) throw std::bad_alloc();

            if (!converted_frame) {
                converted_frame = make_frame();
                converted_frame->format = enc_ctx->pix_fmt;
                converted_frame->width = enc_ctx->width;
                converted_frame->height = enc_ctx->height;
                avcheck(av_frame_get_buffer(converted_frame.get(), 32), "Allocate converted frame buffer");
            } else {
                // The encoder may still reference the previous picture; this copies only in that case.
                avcheck(av_frame_make_writable(converted_frame.get()), "Reuse converted frame buffer");
            }
            sws_scale(sws_ctx.get(), frame->data, frame->linesize, 0, frame->height,
                      converted_frame->data, converted_frame->linesize);
            frame_to_send = converted_frame.get();
        }

        int64_t rel_pts_us = frame_pts_us - origin_us;
        int64_t enc_pts = av_rescale_q(rel_pts_us, microseconds, enc_ctx->time_base);
        if (last_encoded_pts != AV_NOPTS_VALUE && enc_pts <= last_encoded_pts) {
            enc_pts = last_encoded_pts + 1;
        }
        last_encoded_pts = enc_pts;
        frame_to_send->pts = enc_pts;

        if (enc_pts == 0) {
            frame_to_send->pict_type = AV_PICTURE_TYPE_I;
            frame_to_send->flags |= AV_FRAME_FLAG_KEY;
        } else {
            frame_to_send->pict_type = AV_PICTURE_TYPE_NONE;
            frame_to_send->flags &= ~AV_FRAME_FLAG_KEY;
        }

        avcheck(avcodec_send_frame(enc_ctx.get(), frame_to_send), "Send frame to trim video encoder");
        drain_encoder("Write encoded trim video packet", rel_pts_us);
    };

    while (av_read_frame(input.format, packet.get()) >= 0) {
        int in_idx = packet->stream_index;
        if (in_idx < 0 || in_idx >= static_cast<int>(stream_map.size()) || stream_map[in_idx] < 0) {
            av_packet_unref(packet.get());
            continue;
        }

        AVStream* in_st = input.format->streams[in_idx];
        int out_idx = stream_map[in_idx];
        AVStream* out_st = output.format->streams[out_idx];

        int64_t pkt_pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        int64_t pkt_dts = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
        if (pkt_pts == AV_NOPTS_VALUE && pkt_dts == AV_NOPTS_VALUE) {
            av_packet_unref(packet.get());
            continue;
        }

        int64_t pkt_pts_us = av_rescale_q(pkt_pts, in_st->time_base, microseconds);
        int64_t pkt_dts_us = av_rescale_q(pkt_dts, in_st->time_base, microseconds);

        // -------------------------------------------------------------
        // Audio stream handling
        // -------------------------------------------------------------
        if (in_st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (audio_done[in_idx]) {
                av_packet_unref(packet.get());
                continue;
            }

            if (pkt_pts_us > end_us) {
                if (!audio_done[in_idx]) {
                    audio_done[in_idx] = true;
                    completed_audio_streams++;
                }
                av_packet_unref(packet.get());
                if (video_done && completed_audio_streams >= active_audio_streams) {
                    break;
                }
                continue;
            }

            // Privacy: discard audio prior to requested start
            if (pkt_pts_us < start_us || pkt_dts_us < start_us) {
                av_packet_unref(packet.get());
                continue;
            }

            if (!video_started) {
                QueuedAudioPacket q;
                q.pkt = make_packet();
                av_packet_move_ref(q.pkt.get(), packet.get());
                q.in_idx = in_idx;
                q.pts_us = pkt_pts_us;
                q.dts_us = pkt_dts_us;
                audio_queue.push_back(std::move(q));
                continue;
            }

            write_audio_packet(packet.get(), in_idx, pkt_pts_us, pkt_dts_us);
            av_packet_unref(packet.get());

            if (video_done && completed_audio_streams >= active_audio_streams) {
                break;
            }
            continue;
        }

        // -------------------------------------------------------------
        // Video stream handling
        // -------------------------------------------------------------
        if (in_idx == video_idx) {
            if (need_reencode) {
                if (video_done) {
                    av_packet_unref(packet.get());
                    if (pkt_pts_us > end_us + 1'500'000) {
                        break;
                    }
                    continue;
                }

                int ret = avcodec_send_packet(dec_ctx.get(), packet.get());
                av_packet_unref(packet.get());
                if (ret < 0) continue;

                while (avcodec_receive_frame(dec_ctx.get(), dec_frame.get()) == 0) {
                    encode_video_frame(dec_frame.get());
                    av_frame_unref(dec_frame.get());
                    if (video_done) {
                        flush_encoder();
                        break;
                    }
                }

                if (video_done && completed_audio_streams >= active_audio_streams) {
                    break;
                }
                continue;
            } else {
                // Fast Stream Copy Path
                if (video_done) {
                    av_packet_unref(packet.get());
                    if (pkt_pts_us > end_us + 1'500'000) {
                        break;
                    }
                    continue;
                }

                if (!video_started) {
                    if ((packet->flags & AV_PKT_FLAG_KEY) &&
                        (start_seconds <= 0.05 || pkt_pts_us >= start_us - frame_dur_us / 2)) {
                        video_started = true;
                        origin_us = std::min(pkt_pts_us, pkt_dts_us);
                        flush_audio_queue();
                    } else {
                        av_packet_unref(packet.get());
                        continue;
                    }
                }

                if (pkt_dts_us < origin_us || pkt_pts_us < origin_us) {
                    av_packet_unref(packet.get());
                    continue;
                }

                if (pkt_pts_us > end_us) {
                    video_done = true;
                    av_packet_unref(packet.get());
                    if (completed_audio_streams >= active_audio_streams) {
                        break;
                    }
                    continue;
                }

                int64_t rel_pts_us = pkt_pts_us - origin_us;
                int64_t rel_dts_us = pkt_dts_us - origin_us;

                packet->pts = av_rescale_q(rel_pts_us, microseconds, out_st->time_base);
                packet->dts = av_rescale_q(rel_dts_us, microseconds, out_st->time_base);
                if (packet->duration > 0) {
                    packet->duration = av_rescale_q(packet->duration, in_st->time_base, out_st->time_base);
                }
                packet->pos = -1;
                packet->stream_index = out_idx;
                write_monotonic(output.format, packet.get(), last_dts, "Write remuxed trim packet");
                av_packet_unref(packet.get());
                report_progress(rel_pts_us);
                continue;
            }
        }

        av_packet_unref(packet.get());
    }

    // Flush decoder and encoder if EOF was reached
    if (need_reencode && dec_ctx && !video_done) {
        avcodec_send_packet(dec_ctx.get(), nullptr);
        while (avcodec_receive_frame(dec_ctx.get(), dec_frame.get()) == 0) {
            encode_video_frame(dec_frame.get());
            av_frame_unref(dec_frame.get());
            if (video_done) break;
        }
    }
    flush_encoder();

    if (!video_started) {
        throw std::runtime_error("Failed to find video frame in specified range.");
    }

    avcheck(av_write_trailer(output.format), "Finalize trim MP4 trailer");
    avcheck(avio_closep(&output.format->pb), "Flush trim output file");
    output.committed = true;

    if (progress_cb) progress_cb(user, 1.0);
}

// Parameters that must match for packets of one file to play in a stream set up from another.
static bool same_stream(const AVCodecParameters* a, const AVCodecParameters* b) {
    if (a->codec_type != b->codec_type || a->codec_id != b->codec_id) return false;
    if (a->extradata_size != b->extradata_size ||
        (a->extradata_size > 0 && std::memcmp(a->extradata, b->extradata, a->extradata_size) != 0)) return false;
    if (a->codec_type == AVMEDIA_TYPE_VIDEO) return a->width == b->width && a->height == b->height && a->format == b->format;
    return a->sample_rate == b->sample_rate && a->ch_layout.nb_channels == b->ch_layout.nb_channels && a->format == b->format;
}

// Stereo float samples at the rate of the mixed sound track.
struct Stereo { std::vector<float> left, right; };
constexpr int mixed_rate = 48000;

// The sound of one segment: decodes every sound track of a clip (the game, and a separately recorded microphone)
// to 48 kHz stereo float, from the seek point to the segment's end, so clips with any sound settings can be mixed.
class SegmentSound {
public:
    SegmentSound(AVFormatContext* format, const std::vector<int>& tracks, int64_t end_us, size_t number)
        : format_(format), tracks_(tracks), end_us_(end_us), done_(tracks.size(), false), frame_(make_frame()) {
        for (int index : tracks) {
            AVStream* stream = format->streams[index];
            const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
            if (!decoder) throw std::runtime_error("Clip " + std::to_string(number) + " uses an audio codec this build cannot decode.");
            Codec ctx(avcodec_alloc_context3(decoder));
            if (!ctx) throw std::bad_alloc();
            avcheck(avcodec_parameters_to_context(ctx.get(), stream->codecpar), "Configure audio decoder for mixing");
            avcheck(avcodec_open2(ctx.get(), decoder, nullptr), "Open audio decoder for mixing");
            SwrContext* swr = nullptr;
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            avcheck(swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLTP, mixed_rate, &ctx->ch_layout, ctx->sample_fmt, ctx->sample_rate, 0, nullptr),
                "Configure audio resampler");
            resample_.emplace_back(swr);
            avcheck(swr_init(swr), "Initialize audio resampler");
            decoders_.push_back(std::move(ctx));
        }
    }

    // Decodes the packet when it belongs to one of the sound tracks, and says whether it did; the caller unrefs it.
    bool feed(AVPacket* packet) {
        auto track = std::find(tracks_.begin(), tracks_.end(), packet->stream_index);
        if (track == tracks_.end()) return false;
        size_t t = static_cast<size_t>(track - tracks_.begin());
        int64_t pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        if (!done_[t] && pts != AV_NOPTS_VALUE) {
            if (av_rescale_q(pts, format_->streams[packet->stream_index]->time_base, microseconds) > end_us_) done_[t] = true;
            else if (avcodec_send_packet(decoders_[t].get(), packet) >= 0) take(t);
        }
        return true;
    }

    bool done() const { return std::all_of(done_.begin(), done_.end(), [](bool d) { return d; }); }

    // Every track summed from the segment's first picture (origin) for the given number of samples.
    Stereo mix(int64_t origin_us, size_t length) {
        for (size_t t = 0; t < decoders_.size(); ++t) { avcodec_send_packet(decoders_[t].get(), nullptr); take(t); }
        Stereo out{std::vector<float>(length, 0.f), std::vector<float>(length, 0.f)};
        for (const auto& [pts_us, piece] : pieces_) {
            int64_t at = (pts_us - origin_us) * mixed_rate / 1'000'000;
            for (size_t k = 0; k < piece.left.size(); ++k) {
                int64_t slot = at + static_cast<int64_t>(k);
                if (slot < 0 || slot >= static_cast<int64_t>(length)) continue;
                out.left[slot] += piece.left[k]; out.right[slot] += piece.right[k];
            }
        }
        return out;
    }

private:
    void take(size_t t) {
        AVStream* stream = format_->streams[tracks_[t]];
        while (avcodec_receive_frame(decoders_[t].get(), frame_.get()) == 0) {
            int64_t ts = frame_->best_effort_timestamp != AV_NOPTS_VALUE ? frame_->best_effort_timestamp : frame_->pts;
            if (ts != AV_NOPTS_VALUE) {
                int capacity = std::max(swr_get_out_samples(resample_[t].get(), frame_->nb_samples), 0);
                Stereo piece{std::vector<float>(capacity), std::vector<float>(capacity)};
                uint8_t* out[2] = {reinterpret_cast<uint8_t*>(piece.left.data()), reinterpret_cast<uint8_t*>(piece.right.data())};
                int got = swr_convert(resample_[t].get(), out, capacity, const_cast<const uint8_t**>(frame_->extended_data), frame_->nb_samples);
                int64_t pts_us = av_rescale_q(ts, stream->time_base, microseconds);
                if (got > 0 && pts_us <= end_us_) {
                    piece.left.resize(got); piece.right.resize(got);
                    pieces_.emplace_back(pts_us, std::move(piece));
                }
            }
            av_frame_unref(frame_.get());
        }
    }

    struct SwrFree { void operator()(SwrContext* p) const { swr_free(&p); } };
    AVFormatContext* format_;
    std::vector<int> tracks_;
    int64_t end_us_;
    std::vector<bool> done_;
    Frame frame_;
    std::vector<Codec> decoders_;
    std::vector<std::unique_ptr<SwrContext, SwrFree>> resample_;
    std::vector<std::pair<int64_t, Stereo>> pieces_;
};

// One AAC track that a player and a phone both play: each segment's mix is queued at the place where that segment's
// picture starts, so the sound stays in step with the picture. Studio's own Mix mode records the same way (the
// microphone's volume is already applied in its track).
class MixedSound {
public:
    explicit MixedSound(AVFormatContext* output) : output_(output), enc_(audio_encoder()) {
        stream_ = avformat_new_stream(output, nullptr);
        if (!stream_) throw std::bad_alloc();
        avcheck(avcodec_parameters_from_context(stream_->codecpar, enc_.get()), "Copy mixed audio encoder parameters");
        stream_->time_base = enc_->time_base;
    }

    void add(const Stereo& mix, int64_t offset_us, std::vector<int64_t>& last_dts) {
        int64_t target = offset_us * mixed_rate / 1'000'000;
        int64_t queued = written_ + static_cast<int64_t>(pending_.left.size());
        size_t length = mix.left.size();
        size_t skip = queued > target ? static_cast<size_t>(std::min<int64_t>(queued - target, static_cast<int64_t>(length))) : 0;
        if (queued < target) {
            pending_.left.insert(pending_.left.end(), static_cast<size_t>(target - queued), 0.f);
            pending_.right.insert(pending_.right.end(), static_cast<size_t>(target - queued), 0.f);
        }
        for (size_t k = skip; k < length; ++k) {
            pending_.left.push_back(std::clamp(mix.left[k], -1.f, 1.f));
            pending_.right.push_back(std::clamp(mix.right[k], -1.f, 1.f));
        }
        encode(false, last_dts);
    }

    void finish(std::vector<int64_t>& last_dts) {
        encode(true, last_dts);
        avcodec_send_frame(enc_.get(), nullptr);
        receive(last_dts);
    }

private:
    void encode(bool flush, std::vector<int64_t>& last_dts) {
        int size = enc_->frame_size > 0 ? enc_->frame_size : 1024;
        // Frames are read at a moving offset and the sent samples erased once at the end. Erasing every frame from the
        // front moved the whole rest each time: quadratic, most of a minute of copying for a 5-minute clip.
        size_t used = 0;
        while (pending_.left.size() - used >= static_cast<size_t>(size) || (flush && used < pending_.left.size())) {
            int n = std::min<int>(size, static_cast<int>(pending_.left.size() - used));
            auto frame = make_frame();
            frame->nb_samples = size; frame->format = enc_->sample_fmt; frame->sample_rate = mixed_rate;
            avcheck(av_channel_layout_copy(&frame->ch_layout, &enc_->ch_layout), "Copy mixed audio layout");
            avcheck(av_frame_get_buffer(frame.get(), 0), "Allocate mixed audio frame");
            std::vector<float>* channels[2] = {&pending_.left, &pending_.right};
            for (int c = 0; c < 2; ++c) {
                auto* out = reinterpret_cast<float*>(frame->data[c]);
                std::copy_n(channels[c]->data() + used, n, out);
                std::fill(out + n, out + size, 0.f); // The last frame is padded with silence.
            }
            used += static_cast<size_t>(n);
            frame->pts = written_;
            written_ += size;
            avcheck(avcodec_send_frame(enc_.get(), frame.get()), "Send samples to mixed audio encoder");
            receive(last_dts);
        }
        const auto sent = static_cast<std::ptrdiff_t>(used);
        pending_.left.erase(pending_.left.begin(), pending_.left.begin() + sent);
        pending_.right.erase(pending_.right.begin(), pending_.right.begin() + sent);
    }

    void receive(std::vector<int64_t>& last_dts) {
        auto out = make_packet();
        while (avcodec_receive_packet(enc_.get(), out.get()) == 0) {
            out->stream_index = stream_->index;
            av_packet_rescale_ts(out.get(), enc_->time_base, stream_->time_base);
            write_monotonic(output_, out.get(), last_dts, "Write mixed audio packet");
            av_packet_unref(out.get());
        }
    }

    AVFormatContext* output_;
    Codec enc_;
    AVStream* stream_ = nullptr;
    Stereo pending_;      // Mixed samples not yet in an AAC frame.
    int64_t written_ = 0; // Samples already sent to the encoder.
};

void reel(const wchar_t* const* source_paths, const double* starts, const double* ends, int32_t count,
          const wchar_t* target_path, int32_t width, int32_t height, double* used_starts,
          hr_trim_progress_callback progress_cb, void* user, int64_t video_bitrate);

void concat(const wchar_t* const* source_paths, const double* starts, const double* ends, int32_t count,
            const wchar_t* target_path, double* used_starts, hr_trim_progress_callback progress_cb, void* user) {
    struct Input {
        AVFormatContext* format = nullptr;
        std::vector<int> streams; // Video and audio stream indices, in file order.
        std::vector<int> audio;
        int video = -1;
        int64_t start_us = 0, end_us = 0;
        ~Input() { if (format) avformat_close_input(&format); }
    };
    std::vector<std::unique_ptr<Input>> inputs;
    int64_t total_us = 0;
    for (int32_t i = 0; i < count; ++i) {
        if (!source_paths[i] || source_paths[i][0] == L'\0') throw std::runtime_error("Missing concat source path.");
        if (_wcsicmp(source_paths[i], target_path) == 0) throw std::runtime_error("Destination path cannot be one of the sources.");
        if (!std::isfinite(starts[i]) || !std::isfinite(ends[i]) || starts[i] < 0 || ends[i] - starts[i] < 0.1)
            throw std::runtime_error("Segment " + std::to_string(i + 1) + " has no valid time range.");
        auto input = std::make_unique<Input>();
        std::string file = utf8(source_paths[i]);
        avcheck(avformat_open_input(&input->format, file.c_str(), nullptr, nullptr), "Open clip for concatenation");
        avcheck(avformat_find_stream_info(input->format, nullptr), "Read clip stream info for concatenation");
        for (unsigned s = 0; s < input->format->nb_streams; ++s) {
            auto type = input->format->streams[s]->codecpar->codec_type;
            if (type == AVMEDIA_TYPE_VIDEO && input->video < 0) input->video = static_cast<int>(s);
            if (type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO) input->streams.push_back(static_cast<int>(s));
            if (type == AVMEDIA_TYPE_AUDIO) input->audio.push_back(static_cast<int>(s));
        }
        if (input->video < 0) throw std::runtime_error("Clip " + std::to_string(i + 1) + " has no video stream.");
        // Clips recorded with other settings cannot be copied into one file, so the merge re-encodes them all at the
        // first clip's size, the way a 9:16 reel is made. Every clip is checked before the output exists.
        if (!inputs.empty()) {
            const auto& first = *inputs.front();
            bool same = first.streams.size() == input->streams.size();
            for (size_t k = 0; same && k < input->streams.size(); ++k)
                same = same_stream(first.format->streams[first.streams[k]]->codecpar, input->format->streams[input->streams[k]]->codecpar);
            if (!same) {
                const AVCodecParameters* par = first.format->streams[first.video]->codecpar;
                Crop crop = container_crop(par);
                int width = cropped_width(crop, par->width), height = cropped_height(crop, par->height);
                inputs.clear();
                reel(source_paths, starts, ends, count, target_path, width, height, used_starts, progress_cb, user, 0);
                return;
            }
        }
        // Times are relative to the file's own start, the way the gallery shows them.
        int64_t file_start = input->format->start_time != AV_NOPTS_VALUE
            ? av_rescale_q(input->format->start_time, AVRational{1, AV_TIME_BASE}, microseconds) : 0;
        input->start_us = file_start + static_cast<int64_t>(starts[i] * 1'000'000.0);
        input->end_us = file_start + static_cast<int64_t>(ends[i] * 1'000'000.0);
        total_us += input->end_us - input->start_us;
        inputs.push_back(std::move(input));
    }

    TrimOutputGuard output(target_path);
    std::string out_file = utf8(target_path);
    avcheck(avformat_alloc_output_context2(&output.format, nullptr, "mp4", out_file.c_str()), "Allocate concat output context");
    if (!output.format) throw std::bad_alloc();
    const auto& first = *inputs.front();
    // A player and a phone play only the first sound track, so a separately recorded microphone is mixed into one
    // track. The picture is still copied; one sound track is copied as it is.
    bool mix_sound = first.audio.size() > 1;
    for (int index : first.streams) {
        AVStream* in_st = first.format->streams[index];
        if (mix_sound && in_st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) continue;
        AVStream* out_st = avformat_new_stream(output.format, nullptr);
        if (!out_st) throw std::bad_alloc();
        avcheck(avcodec_parameters_copy(out_st->codecpar, in_st->codecpar), "Copy concat stream parameters");
        out_st->codecpar->codec_tag = out_st->codecpar->codec_id == AV_CODEC_ID_HEVC ? MKTAG('h', 'v', 'c', '1') : 0;
        out_st->time_base = in_st->time_base;
        out_st->avg_frame_rate = in_st->avg_frame_rate;
        out_st->r_frame_rate = in_st->r_frame_rate;
        out_st->disposition = in_st->disposition;
        av_dict_copy(&out_st->metadata, in_st->metadata, 0);
    }
    std::unique_ptr<MixedSound> mixed = mix_sound ? std::make_unique<MixedSound>(output.format) : nullptr;
    avcheck(avio_open(&output.format->pb, out_file.c_str(), AVIO_FLAG_WRITE), "Open concat output file");
    AVDictionary* options = nullptr;
    av_dict_set(&options, "movflags", "+faststart", 0);
    int res = avformat_write_header(output.format, &options);
    av_dict_free(&options);
    avcheck(res, "Write concat MP4 header");

    std::vector<int64_t> last_dts(output.format->nb_streams, AV_NOPTS_VALUE);
    auto packet = make_packet();
    int64_t offset_us = 0;
    int packets = 0;
    for (size_t n = 0; n < inputs.size(); ++n) {
        auto& input = *inputs[n];
        std::vector<int> map(input.format->nb_streams, -1);
        size_t copied = 0;
        for (int index : input.streams)
            if (!mix_sound || input.format->streams[index]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) map[index] = static_cast<int>(copied++);
        std::unique_ptr<SegmentSound> sound = mix_sound ? std::make_unique<SegmentSound>(input.format, input.audio, input.end_us, n + 1) : nullptr;
        AVStream* vst = input.format->streams[input.video];
        // Backward seek lands on the last keyframe at or before the start: stream copy can only begin there.
        avcheck(av_seek_frame(input.format, input.video, av_rescale_q(input.start_us, microseconds, vst->time_base), AVSEEK_FLAG_BACKWARD),
            "Seek clip for concatenation");
        int64_t origin_us = AV_NOPTS_VALUE, segment_end_us = 0;
        std::vector<bool> done(input.format->nb_streams, false);
        size_t finished = 0;
        struct Held { Packet packet; int64_t pts_us, dts_us; };
        std::vector<Held> held; // Audio read before the first video keyframe fixes the segment's origin.
        auto emit = [&](AVPacket* pkt, int64_t pts_us, int64_t dts_us) {
            AVStream* in_st = input.format->streams[pkt->stream_index];
            AVStream* out_st = output.format->streams[map[pkt->stream_index]];
            int64_t duration_us = pkt->duration > 0 ? av_rescale_q(pkt->duration, in_st->time_base, microseconds) : 0;
            segment_end_us = std::max(segment_end_us, pts_us - origin_us + duration_us);
            pkt->pts = av_rescale_q(offset_us + pts_us - origin_us, microseconds, out_st->time_base);
            pkt->dts = av_rescale_q(offset_us + std::max(dts_us, origin_us) - origin_us, microseconds, out_st->time_base);
            pkt->duration = av_rescale_q(duration_us, microseconds, out_st->time_base);
            pkt->pos = -1;
            pkt->stream_index = map[pkt->stream_index];
            write_monotonic(output.format, pkt, last_dts, "Write concatenated packet");
        };
        while (!(finished >= copied && (!sound || sound->done())) && av_read_frame(input.format, packet.get()) >= 0) {
            if (sound && sound->feed(packet.get())) { av_packet_unref(packet.get()); continue; }
            int in_idx = packet->stream_index;
            if (in_idx < 0 || in_idx >= static_cast<int>(map.size()) || map[in_idx] < 0 || done[in_idx]) { av_packet_unref(packet.get()); continue; }
            AVStream* in_st = input.format->streams[in_idx];
            int64_t pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            int64_t dts = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
            if (pts == AV_NOPTS_VALUE) { av_packet_unref(packet.get()); continue; }
            int64_t pts_us = av_rescale_q(pts, in_st->time_base, microseconds);
            int64_t dts_us = av_rescale_q(dts, in_st->time_base, microseconds);
            if (pts_us > input.end_us) { done[in_idx] = true; ++finished; av_packet_unref(packet.get()); continue; }
            if (in_idx == input.video) {
                if (origin_us == AV_NOPTS_VALUE) {
                    if (!(packet->flags & AV_PKT_FLAG_KEY)) { av_packet_unref(packet.get()); continue; }
                    origin_us = pts_us;
                    for (auto& h : held) if (h.pts_us >= origin_us) emit(h.packet.get(), h.pts_us, h.dts_us);
                    held.clear();
                }
                emit(packet.get(), pts_us, dts_us);
            } else if (origin_us == AV_NOPTS_VALUE) {
                Held h{make_packet(), pts_us, dts_us};
                av_packet_move_ref(h.packet.get(), packet.get());
                held.push_back(std::move(h));
                continue;
            } else if (pts_us >= origin_us) {
                emit(packet.get(), pts_us, dts_us);
            }
            av_packet_unref(packet.get());
            if (progress_cb && total_us > 0 && ++packets % 50 == 0 &&
                progress_cb(user, std::clamp(static_cast<double>(offset_us + segment_end_us) / static_cast<double>(total_us), 0.0, 0.99)) != 0)
                throw std::runtime_error("Concatenation cancelled by the user.");
        }
        if (origin_us == AV_NOPTS_VALUE) throw std::runtime_error("Segment " + std::to_string(n + 1) + " has no keyframe in its time range.");
        if (used_starts) {
            int64_t file_start = input.format->start_time != AV_NOPTS_VALUE
                ? av_rescale_q(input.format->start_time, AVRational{1, AV_TIME_BASE}, microseconds) : 0;
            used_starts[n] = static_cast<double>(origin_us - file_start) / 1'000'000.0;
        }
        if (mixed) mixed->add(sound->mix(origin_us, static_cast<size_t>(segment_end_us * mixed_rate / 1'000'000)), offset_us, last_dts);
        offset_us += segment_end_us;
    }
    if (mixed) mixed->finish(last_dts);
    avcheck(av_write_trailer(output.format), "Finalize concat MP4 trailer");
    avcheck(avio_closep(&output.format->pb), "Flush concat output file");
    output.committed = true;
    if (progress_cb) progress_cb(user, 1.0);
}

// Pictures a clip decoded on the GPU keeps there before the oldest is copied to memory (see reel).
constexpr size_t gpu_copy_delay = 4;

// A clip's video decoder. A game recording's AV1 has one tile per picture, which keeps libdav1d on about one core: it
// decoded slower than the scaling and encoding together, so the GPU decodes when it can, as in the player.
static Codec open_video_decoder(const wchar_t* path, AVFormatContext* format, int video, AVBufferRef* gpu, size_t number) {
    const AVCodecParameters* par = format->streams[video]->codecpar;
    const AVCodec* hardware = gpu ? d3d11_decoder(par->codec_id) : nullptr;
    bool gpu_decodes = hardware && decodes_on_gpu(utf8(path), video, hardware, gpu);
    if (hardware && !gpu_decodes) ffmpeg_detail.clear(); // The GPU's refusal ("doesn't support hardware accelerated AV1") must not tag later errors.
    const AVCodec* decoder = gpu_decodes ? hardware : avcodec_find_decoder(par->codec_id);
    if (!decoder) throw std::runtime_error("Clip " + std::to_string(number) + " uses a video codec this build cannot decode.");
    Codec dec(avcodec_alloc_context3(decoder));
    if (!dec) throw std::bad_alloc();
    avcheck(avcodec_parameters_to_context(dec.get(), par), "Configure reel video decoder");
    if (gpu_decodes) {
        dec->hw_device_ctx = av_buffer_ref(gpu);
        if (!dec->hw_device_ctx) throw std::bad_alloc();
        dec->get_format = prefer_d3d11;
        dec->extra_hw_frames = static_cast<int>(gpu_copy_delay) + 1; // The pictures reel() holds on the GPU.
    } else {
        dec->thread_count = 0; // Let FFmpeg pick the thread count for this machine.
    }
    avcheck(avcodec_open2(dec.get(), decoder, nullptr), "Open reel video decoder");
    return dec;
}

// video_bitrate 0 picks one from the first clip; any other value is a strict cap for a file that must fit a size.
void reel(const wchar_t* const* source_paths, const double* starts, const double* ends, int32_t count,
          const wchar_t* target_path, int32_t width, int32_t height, double* used_starts,
          hr_trim_progress_callback progress_cb, void* user, int64_t video_bitrate) {
    struct Input {
        AVFormatContext* format = nullptr;
        int video = -1;
        std::vector<int> audio; // Every sound track: game, and a separately recorded microphone.
        Crop crop;
        int64_t file_start = 0, start_us = 0, end_us = 0;
        ~Input() { if (format) avformat_close_input(&format); }
    };
    std::vector<std::unique_ptr<Input>> inputs;
    int64_t total_us = 0;
    for (int32_t i = 0; i < count; ++i) {
        if (!source_paths[i] || source_paths[i][0] == L'\0') throw std::runtime_error("Missing reel source path.");
        if (_wcsicmp(source_paths[i], target_path) == 0) throw std::runtime_error("Destination path cannot be one of the sources.");
        if (!std::isfinite(starts[i]) || !std::isfinite(ends[i]) || starts[i] < 0 || ends[i] - starts[i] < 0.1)
            throw std::runtime_error("Segment " + std::to_string(i + 1) + " has no valid time range.");
        auto input = std::make_unique<Input>();
        std::string file = utf8(source_paths[i]);
        avcheck(avformat_open_input(&input->format, file.c_str(), nullptr, nullptr), "Open clip for the reel");
        avcheck(avformat_find_stream_info(input->format, nullptr), "Read clip stream info for the reel");
        input->video = av_find_best_stream(input->format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (input->video < 0) throw std::runtime_error("Clip " + std::to_string(i + 1) + " has no video stream.");
        for (unsigned s = 0; s < input->format->nb_streams; ++s)
            if (input->format->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) input->audio.push_back(static_cast<int>(s));
        input->crop = container_crop(input->format->streams[input->video]->codecpar);
        input->file_start = input->format->start_time != AV_NOPTS_VALUE
            ? av_rescale_q(input->format->start_time, AVRational{1, AV_TIME_BASE}, microseconds) : 0;
        input->start_us = input->file_start + static_cast<int64_t>(starts[i] * 1'000'000.0);
        input->end_us = input->file_start + static_cast<int64_t>(ends[i] * 1'000'000.0);
        total_us += input->end_us - input->start_us;
        inputs.push_back(std::move(input));
    }

    // The encoder takes its colour description and clock from the first clip.
    const auto& first = *inputs.front();
    AVStream* first_video = first.format->streams[first.video];
    Codec first_params(avcodec_alloc_context3(nullptr));
    if (!first_params) throw std::bad_alloc();
    avcheck(avcodec_parameters_to_context(first_params.get(), first_video->codecpar), "Read first clip video parameters");
    int64_t source_bitrate = first_video->codecpar->bit_rate > 0 ? first_video->codecpar->bit_rate : first.format->bit_rate;
    // shortcut: a fixed 6-16 Mbit/s window suits phone uploads and the merge of mixed clips; make it a setting if people export for other sites.
    int64_t bitrate = video_bitrate > 0 ? video_bitrate
        : std::clamp<int64_t>(source_bitrate > 0 ? source_bitrate : 10'000'000, 6'000'000, 16'000'000);
    Codec enc = open_h264_encoder(first_params.get(), first_video, bitrate, width, height, video_bitrate > 0);

    TrimOutputGuard output(target_path);
    std::string out_file = utf8(target_path);
    avcheck(avformat_alloc_output_context2(&output.format, nullptr, "mp4", out_file.c_str()), "Allocate reel output context");
    if (!output.format) throw std::bad_alloc();
    AVStream* out_video = avformat_new_stream(output.format, nullptr);
    if (!out_video) throw std::bad_alloc();
    avcheck(avcodec_parameters_from_context(out_video->codecpar, enc.get()), "Copy reel encoder parameters");
    out_video->codecpar->codec_tag = 0;
    out_video->time_base = enc->time_base;
    out_video->avg_frame_rate = out_video->r_frame_rate = enc->framerate;
    bool any_sound = std::any_of(inputs.begin(), inputs.end(), [](const auto& in) { return !in->audio.empty(); });
    std::unique_ptr<MixedSound> mixed = any_sound ? std::make_unique<MixedSound>(output.format) : nullptr;
    avcheck(avio_open(&output.format->pb, out_file.c_str(), AVIO_FLAG_WRITE), "Open reel output file");
    AVDictionary* options = nullptr;
    av_dict_set(&options, "movflags", "+faststart", 0);
    int res = avformat_write_header(output.format, &options);
    av_dict_free(&options);
    avcheck(res, "Write reel MP4 header");

    std::vector<int64_t> last_dts(output.format->nb_streams, AV_NOPTS_VALUE);
    auto packet = make_packet();
    auto decoded = make_frame();
    auto encoded = make_packet();
    Frame converted;
    Sws sws;
    // shortcut: the default GPU decodes; on a PC whose other GPU is the one with the clips' codec, the CPU decodes. Use
    // the recording GPU (hr_config gpu_device) if such PCs turn up.
    AVBufferRef* device = nullptr;
    if (av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) < 0) ffmpeg_detail.clear();
    Buffer gpu(device);
    auto copied = make_frame(); // A picture decoded on the GPU, in memory.
    int64_t offset_us = 0, last_pts = AV_NOPTS_VALUE;
    int frames = 0;
    auto drain = [&] {
        while (avcodec_receive_packet(enc.get(), encoded.get()) == 0) {
            encoded->stream_index = out_video->index;
            av_packet_rescale_ts(encoded.get(), enc->time_base, out_video->time_base);
            encoded->pos = -1;
            write_monotonic(output.format, encoded.get(), last_dts, "Write reel video packet");
            av_packet_unref(encoded.get());
        }
    };

    for (size_t n = 0; n < inputs.size(); ++n) {
        auto& input = *inputs[n];
        AVStream* vst = input.format->streams[input.video];
        Codec dec = open_video_decoder(source_paths[n], input.format, input.video, gpu.get(), n + 1);
        avcheck(av_seek_frame(input.format, input.video, av_rescale_q(input.start_us, microseconds, vst->time_base), AVSEEK_FLAG_BACKWARD),
            "Seek clip for the reel");
        int64_t frame_us = vst->avg_frame_rate.num > 0 ? av_rescale_q(1, av_inv_q(vst->avg_frame_rate), microseconds) : 16'667;
        int64_t origin_us = AV_NOPTS_VALUE, segment_end_us = 0;
        bool video_done = false;
        SegmentSound sound(input.format, input.audio, input.end_us, n + 1);
        // Takes the centre of the picture in the reel's shape, scales it to the reel size and encodes it.
        auto encode = [&](AVFrame* frame) {
            int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
            if (ts == AV_NOPTS_VALUE) return;
            int64_t pts_us = av_rescale_q(ts, vst->time_base, microseconds);
            if (pts_us < input.start_us) return; // Frames before the cut are decoded only to reach it.
            if (pts_us > input.end_us) { video_done = true; return; }
            if (origin_us == AV_NOPTS_VALUE) origin_us = pts_us;
            apply_crop(frame, input.crop);
            int w = frame->width, h = frame->height, band_w = w, band_h = h;
            if (static_cast<int64_t>(w) * height > static_cast<int64_t>(h) * width) band_w = std::max(2, static_cast<int>(static_cast<int64_t>(h) * width / height) & ~1);
            else band_h = std::max(2, static_cast<int>(static_cast<int64_t>(w) * height / width) & ~1);
            frame->crop_left = ((w - band_w) / 2) & ~1; frame->crop_right = w - band_w - frame->crop_left;
            frame->crop_top = ((h - band_h) / 2) & ~1; frame->crop_bottom = h - band_h - frame->crop_top;
            avcheck(av_frame_apply_cropping(frame, AV_FRAME_CROP_UNALIGNED), "Crop frame to the reel's shape");
            sws.reset(sws_getCachedContext(sws.release(), frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                enc->width, enc->height, enc->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr));
            if (!sws) throw std::bad_alloc();
            if (!converted) {
                converted = make_frame();
                converted->format = enc->pix_fmt; converted->width = enc->width; converted->height = enc->height;
                avcheck(av_frame_get_buffer(converted.get(), 32), "Allocate reel frame buffer");
            } else {
                avcheck(av_frame_make_writable(converted.get()), "Reuse reel frame buffer");
            }
            sws_scale(sws.get(), frame->data, frame->linesize, 0, frame->height, converted->data, converted->linesize);
            int64_t rel_us = pts_us - origin_us;
            int64_t pts = av_rescale_q(offset_us + rel_us, microseconds, enc->time_base);
            if (last_pts != AV_NOPTS_VALUE && pts <= last_pts) pts = last_pts + 1;
            bool first_frame = last_pts == AV_NOPTS_VALUE;
            last_pts = pts;
            converted->pts = pts;
            converted->pict_type = first_frame ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
            if (first_frame) converted->flags |= AV_FRAME_FLAG_KEY; else converted->flags &= ~AV_FRAME_FLAG_KEY;
            avcheck(avcodec_send_frame(enc.get(), converted.get()), "Send frame to reel encoder");
            drain();
            segment_end_us = std::max(segment_end_us, rel_us + frame_us);
            if (progress_cb && total_us > 0 && ++frames % 15 == 0 &&
                progress_cb(user, std::clamp(static_cast<double>(offset_us + rel_us) / static_cast<double>(total_us), 0.0, 0.99)) != 0)
                throw std::runtime_error("Reel cancelled by the user.");
        };
        std::deque<Frame> on_gpu; // Decoded on the GPU, not yet copied to memory.
        // Encodes a decoded picture, or with none the pictures left on the GPU. A GPU picture is copied a few pictures
        // later: copied at once, every copy waited for the GPU to finish it and all took as long as decoding on the CPU.
        auto take = [&](AVFrame* frame) {
            bool gpu_picture = frame && frame->format == AV_PIX_FMT_D3D11;
            if (gpu_picture) { on_gpu.push_back(make_frame()); av_frame_move_ref(on_gpu.back().get(), frame); }
            // A picture in memory (the decoder left the GPU mid-clip) comes after the ones still on the GPU.
            while (!video_done && !on_gpu.empty() && (!gpu_picture || on_gpu.size() > gpu_copy_delay)) {
                avcheck(av_hwframe_transfer_data(copied.get(), on_gpu.front().get(), 0), "Copy a decoded picture from the GPU");
                // Timestamps, and the top and left crop a decoder leaves on a GPU picture.
                avcheck(av_frame_copy_props(copied.get(), on_gpu.front().get()), "Copy decoded picture properties");
                avcheck(av_frame_apply_cropping(copied.get(), AV_FRAME_CROP_UNALIGNED), "Crop a decoded picture");
                on_gpu.pop_front();
                encode(copied.get());
                av_frame_unref(copied.get());
            }
            if (frame && !gpu_picture) { encode(frame); av_frame_unref(frame); }
        };
        while (!(video_done && sound.done()) && av_read_frame(input.format, packet.get()) >= 0) {
            if (!sound.feed(packet.get()) && packet->stream_index == input.video && !video_done) {
                int sent = avcodec_send_packet(dec.get(), packet.get());
                // A GPU that fails a picture is busy or lost, not reading a damaged packet: stop, rather than report
                // success with the picture broken up to the next keyframe.
                if (sent < 0 && sent != AVERROR_INVALIDDATA && dec->hw_device_ctx) avcheck(sent, "Decode a picture on the GPU");
                if (sent >= 0)
                    while (!video_done && avcodec_receive_frame(dec.get(), decoded.get()) == 0) take(decoded.get());
            }
            av_packet_unref(packet.get());
        }
        if (!video_done) {
            avcodec_send_packet(dec.get(), nullptr); // End of file inside the segment: take the frames still in the decoder.
            while (!video_done && avcodec_receive_frame(dec.get(), decoded.get()) == 0) take(decoded.get());
        }
        take(nullptr);
        if (origin_us == AV_NOPTS_VALUE) throw std::runtime_error("Segment " + std::to_string(n + 1) + " has no picture in its time range.");
        if (used_starts) used_starts[n] = static_cast<double>(origin_us - input.file_start) / 1'000'000.0;
        if (mixed) mixed->add(sound.mix(origin_us, static_cast<size_t>(segment_end_us * mixed_rate / 1'000'000)), offset_us, last_dts);
        offset_us += segment_end_us;
    }
    avcheck(avcodec_send_frame(enc.get(), nullptr), "Flush reel encoder");
    drain();
    if (mixed) mixed->finish(last_dts);
    avcheck(av_write_trailer(output.format), "Finalize reel MP4 trailer");
    avcheck(avio_closep(&output.format->pb), "Flush reel output file");
    output.committed = true;
    if (progress_cb) progress_cb(user, 1.0);
}

void compress(const wchar_t* source_path, double start_seconds, double end_seconds, const wchar_t* target_path,
              int32_t max_height, int64_t video_bitrate, hr_trim_progress_callback progress_cb, void* user) {
    int width = 0, height = 0;
    {
        AVFormatContext* format = nullptr;
        std::string file = utf8(source_path);
        avcheck(avformat_open_input(&format, file.c_str(), nullptr, nullptr), "Open clip to compress");
        std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> close(format, [](AVFormatContext* f) { avformat_close_input(&f); });
        avcheck(avformat_find_stream_info(format, nullptr), "Read clip stream info to compress");
        int video = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (video < 0) throw std::runtime_error("The clip has no video stream.");
        const AVCodecParameters* par = format->streams[video]->codecpar;
        Crop crop = container_crop(par);
        width = cropped_width(crop, par->width); height = cropped_height(crop, par->height);
    }
    if (width <= 0 || height <= 0) throw std::runtime_error("The clip's picture size is unknown.");
    // Same shape as the picture, so nothing is cropped away; only scaled down to the height limit.
    int out_height = std::min(height, static_cast<int>(max_height)) & ~1;
    int out_width = std::max(16, static_cast<int>(static_cast<int64_t>(width) * out_height / height) & ~1);
    reel(&source_path, &start_seconds, &end_seconds, 1, target_path, out_width, out_height, nullptr, progress_cb, user, video_bitrate);
}

} // namespace hr
