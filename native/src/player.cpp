#include "common.h"
#include <ksmedia.h>

namespace hr {

struct AudioPlayback {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    WAVEFORMATEX* mix_format = nullptr;
    SwrContext* resampler = nullptr;
    AVChannelLayout in_layout{};
    AVSampleFormat in_fmt = AV_SAMPLE_FMT_NONE;
    int in_rate = 0;
    UINT32 buffer_frames = 0;
    bool ready = false;

    bool configure_resampler(const AVChannelLayout* src_layout, AVSampleFormat src_fmt, int src_rate) {
        if (!src_layout || src_rate <= 0 || src_fmt < 0) return false;
        if (src_layout->nb_channels <= 0 || !av_channel_layout_check(src_layout)) return false;
        if (!mix_format || mix_format->nSamplesPerSec == 0 || mix_format->nChannels == 0) return false;

        AVChannelLayout out_layout{};
        if (mix_format->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix_format);
            if (ext->dwChannelMask) av_channel_layout_from_mask(&out_layout, ext->dwChannelMask);
            else av_channel_layout_default(&out_layout, mix_format->nChannels);
        } else {
            av_channel_layout_default(&out_layout, mix_format->nChannels);
        }

        if (!av_channel_layout_check(&out_layout) || out_layout.nb_channels <= 0) {
            av_channel_layout_uninit(&out_layout);
            av_channel_layout_default(&out_layout, mix_format->nChannels);
        }

        AVSampleFormat out_fmt = (mix_format->wBitsPerSample == 32) ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16;

        SwrContext* new_resampler = nullptr;
        int res = swr_alloc_set_opts2(&new_resampler, &out_layout, out_fmt, mix_format->nSamplesPerSec,
                                      src_layout, src_fmt, src_rate, 0, nullptr);
        av_channel_layout_uninit(&out_layout);
        if (res < 0 || !new_resampler) return false;
        if (swr_init(new_resampler) < 0) {
            swr_free(&new_resampler);
            return false;
        }

        if (resampler) swr_free(&resampler);
        resampler = new_resampler;

        av_channel_layout_uninit(&in_layout);
        if (av_channel_layout_copy(&in_layout, src_layout) < 0) {
            swr_free(&resampler);
            in_fmt = AV_SAMPLE_FMT_NONE;
            in_rate = 0;
            return false;
        }
        in_fmt = src_fmt;
        in_rate = src_rate;
        return true;
    }

    explicit AudioPlayback(AVCodecContext* codec) {
        if (!codec) return;
        try {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return;
            ComPtr<IMMDevice> device;
            if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) return;
            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) return;
            if (FAILED(client->GetMixFormat(&mix_format)) || !mix_format) return;
            if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 5'000'000, 0, mix_format, nullptr))) return;
            if (FAILED(client->GetBufferSize(&buffer_frames))) return;
            if (FAILED(client->GetService(IID_PPV_ARGS(&render)))) return;
            ready = true;

            if (codec->sample_rate > 0 && codec->sample_fmt >= 0 &&
                codec->ch_layout.nb_channels > 0 && av_channel_layout_check(&codec->ch_layout)) {
                configure_resampler(&codec->ch_layout, codec->sample_fmt, codec->sample_rate);
            }
        } catch (...) {
            ready = false;
        }
    }

    ~AudioPlayback() {
        if (client) client->Stop();
        if (resampler) swr_free(&resampler);
        av_channel_layout_uninit(&in_layout);
        if (mix_format) CoTaskMemFree(mix_format);
    }

    std::atomic<float> volume{1.0f};

    void set_volume(float v) {
        volume.store(std::clamp(v, 0.0f, 1.0f));
    }

    void reset() {
        if (client) client->Reset();
        if (resampler && swr_is_initialized(resampler)) {
            swr_close(resampler);
            swr_init(resampler);
        }
    }

    void write(AVFrame* frame) {
        if (!ready || !render || !frame) return;
        if (frame->nb_samples <= 0 || frame->sample_rate <= 0 || frame->format < 0) return;
        if (!frame->extended_data || !frame->extended_data[0]) return;
        if (frame->ch_layout.nb_channels <= 0 || !av_channel_layout_check(&frame->ch_layout)) return;

        if (!resampler ||
            av_channel_layout_compare(&in_layout, &frame->ch_layout) != 0 ||
            in_fmt != static_cast<AVSampleFormat>(frame->format) ||
            in_rate != frame->sample_rate) {
            if (!configure_resampler(&frame->ch_layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate)) {
                return;
            }
        }

        int out_samples = static_cast<int>(av_rescale_rnd(swr_get_delay(resampler, frame->sample_rate) + frame->nb_samples,
                                                          mix_format->nSamplesPerSec, frame->sample_rate, AV_ROUND_UP));
        if (out_samples <= 0) return;
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) return;
        if (padding >= buffer_frames) return;
        UINT32 available = buffer_frames - padding;
        UINT32 to_write = std::min(static_cast<UINT32>(out_samples), available);
        if (to_write == 0) return;

        BYTE* dest = nullptr;
        if (FAILED(render->GetBuffer(to_write, &dest))) return;
        uint8_t* out_ptrs[1]{dest};
        const uint8_t** in_ptrs = const_cast<const uint8_t**>(frame->extended_data);
        int converted = swr_convert(resampler, out_ptrs, to_write, in_ptrs, frame->nb_samples);
        if (converted > 0) {
            float vol = volume.load();
            if (vol <= 0.0001f) {
                memset(dest, 0, static_cast<size_t>(converted) * mix_format->nBlockAlign);
            } else if (vol < 0.999f || vol > 1.001f) {
                if (mix_format->wBitsPerSample == 32) {
                    float* s = reinterpret_cast<float*>(dest);
                    int total = converted * mix_format->nChannels;
                    for (int i = 0; i < total; ++i) {
                        s[i] *= vol;
                    }
                } else if (mix_format->wBitsPerSample == 16) {
                    int16_t* s = reinterpret_cast<int16_t*>(dest);
                    int total = converted * mix_format->nChannels;
                    for (int i = 0; i < total; ++i) {
                        s[i] = static_cast<int16_t>(std::clamp<int>(static_cast<int>(s[i] * vol), -32768, 32767));
                    }
                }
            }
            render->ReleaseBuffer(converted, 0);
        } else {
            render->ReleaseBuffer(0, 0);
        }
    }
};

struct PlayerImpl {
    AVFormatContext* format = nullptr;
    Crop crop; // Container cropping, applied to every frame shown.
    int video_stream_idx = -1;
    int audio_stream_idx = -1;
    Codec video_codec;
    Codec audio_codec;
    SwsContext* sws = nullptr;

    int out_width = 0;
    int out_height = 0;
    int out_stride = 0;
    double duration_sec = 0.0;
    double fps = 60.0;

    std::unique_ptr<AudioPlayback> audio_playback;
    std::atomic<float> volume{1.0f};

    std::atomic<bool> playing{false};
    std::atomic<bool> ended{false};
    std::atomic<bool> stop_worker{false};
    std::atomic<bool> seek_requested{false};
    std::atomic<double> seek_target_sec{0.0};
    std::atomic<double> current_pts_sec{0.0};

    std::mutex frame_mutex;
    std::vector<uint8_t> frame_bgra;
    std::vector<uint8_t> back_bgra; // Decode-thread scratch, swapped into frame_bgra under frame_mutex.
    double frame_pts = 0.0;
    bool has_new_frame = false;

    Frame downloaded = make_frame(); // System-memory copy of a GPU-decoded frame, reused per frame.

    // Scales outside the lock so the UI thread's read_frame never waits for a conversion. A D3D11 (GPU-decoded)
    // frame is first copied to system memory; the scaler follows the actual frame format and size, so a stream
    // that changes either mid-way is converted correctly instead of being read with stale parameters.
    void publish_frame(AVFrame* frame, double pts) {
        AVFrame* source = frame;
        if (frame->format == AV_PIX_FMT_D3D11) {
            av_frame_unref(downloaded.get());
            if (av_hwframe_transfer_data(downloaded.get(), frame, 0) < 0) return;
            source = downloaded.get();
        }
        apply_crop(source, crop);
        sws = sws_getCachedContext(sws, source->width, source->height, static_cast<AVPixelFormat>(source->format),
                                   out_width, out_height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) return;
        if (back_bgra.size() != frame_bgra.size()) back_bgra.resize(frame_bgra.size());
        uint8_t* dst_planes[1]{back_bgra.data()};
        int dst_strides[1]{out_stride};
        sws_scale(sws, source->data, source->linesize, 0, source->height, dst_planes, dst_strides);
        std::lock_guard<std::mutex> lock(frame_mutex);
        frame_bgra.swap(back_bgra);
        frame_pts = pts;
        has_new_frame = true;
    }

    std::thread worker;
    std::condition_variable cv;
    std::mutex cv_mutex;

    std::mutex seek_mutex;
    std::condition_variable seek_done_cv;
    // Seeks are numbered and player_seek waits for its own number, so a seek that lands late cannot release a newer one.
    std::atomic<uint64_t> seek_requested_gen{0}, seek_done_gen{0}; // Equal: no seek is pending.

    std::mutex preview_mutex;
    AVFormatContext* preview_format = nullptr;
    Codec preview_codec;

    int64_t clock_start_qpc = 0;
    double clock_start_pts = 0.0;

    ~PlayerImpl() {
        {
            // Flags the worker waits on change under its mutex: a wakeup sent between its check and its sleep would be
            // lost, and join() below would wait forever. player_play and player_seek do the same.
            std::lock_guard<std::mutex> lock(cv_mutex);
            stop_worker = true;
            playing = false;
        }
        seek_done_gen = seek_requested_gen.load();
        cv.notify_all();
        seek_done_cv.notify_all();
        if (worker.joinable()) worker.join();

        {
            std::lock_guard<std::mutex> lock(preview_mutex);
            if (preview_format) avformat_close_input(&preview_format);
            preview_codec.reset();
        }

        if (sws) sws_freeContext(sws);
        if (format) avformat_close_input(&format);
    }

    void start_worker() {
        worker = std::thread([this] { worker_loop(); });
    }

    void perform_seek(double target) {
        if (target < 0.0) target = 0.0;
        if (duration_sec > 0.0 && target > duration_sec) target = duration_sec;

        AVRational tb = format->streams[video_stream_idx]->time_base;
        int64_t ts = static_cast<int64_t>(target / av_q2d(tb));
        int seek_flags = (target <= 0.05) ? (AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY) : AVSEEK_FLAG_BACKWARD;
        av_seek_frame(format, video_stream_idx, (target <= 0.05 ? 0 : ts), seek_flags);

        avcodec_flush_buffers(video_codec.get());
        if (audio_codec) {
            avcodec_flush_buffers(audio_codec.get());
            if (audio_playback) audio_playback->reset();
        }

        auto packet = make_packet();
        auto frame = make_frame();
        // Frames between the keyframe and the target are decoded but not shown: publishing them made the picture
        // and the reported position run through the seconds before the target while a seek was still in progress.
        // If the target is never reached (end of file, decode budget), the last decoded frame is shown instead.
        auto last = make_frame();
        double last_pts = target;
        bool reached = false;
        for (int attempts = 0; attempts < 300 && av_read_frame(format, packet.get()) >= 0; ++attempts) {
            if (packet->stream_index == video_stream_idx) {
                if (avcodec_send_packet(video_codec.get(), packet.get()) >= 0) {
                    if (avcodec_receive_frame(video_codec.get(), frame.get()) >= 0) {
                        double pts = target;
                        if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            pts = frame->best_effort_timestamp * av_q2d(tb);
                        } else if (frame->pts != AV_NOPTS_VALUE) {
                            pts = frame->pts * av_q2d(tb);
                        }
                        if (target <= 0.05 || pts >= target - 0.05) {
                            publish_frame(frame.get(), pts);
                            current_pts_sec = pts;
                            reached = true;
                            av_packet_unref(packet.get());
                            break;
                        }
                        av_frame_unref(last.get());
                        av_frame_move_ref(last.get(), frame.get());
                        last_pts = pts;
                    }
                }
            }
            av_packet_unref(packet.get());
        }
        if (!reached && last->buf[0]) {
            publish_frame(last.get(), last_pts);
            current_pts_sec = last_pts;
        }

        clock_start_qpc = qpc_100ns();
        clock_start_pts = current_pts_sec.load();
        ended = false;
    }

    void worker_loop() {
        Apartment apartment;
        PreciseTimer pacer; // Video pacing at the frame rate needs sub-millisecond wakeups.
        // Reused for every packet; avcodec_receive_frame unreferences the frame before filling it.
        auto packet = make_packet();
        auto frame = make_frame();
        while (!stop_worker) {
            if (!playing && !seek_requested) {
                std::unique_lock<std::mutex> lock(cv_mutex);
                cv.wait(lock, [&] { return playing.load() || stop_worker.load() || seek_requested.load(); });
            }
            if (stop_worker) break;

            if (seek_requested) {
                double target;
                uint64_t generation;
                {
                    // Target and number are taken together: a request landing between the two would mislabel this seek.
                    std::lock_guard<std::mutex> lock(seek_mutex);
                    target = seek_target_sec.load();
                    generation = seek_requested_gen.load();
                    seek_requested = false;
                }
                perform_seek(target);
                { std::lock_guard<std::mutex> lock(seek_mutex); seek_done_gen = generation; } // Under player_seek's mutex, for the same reason.
                seek_done_cv.notify_all();
                continue;
            }

            int ret = av_read_frame(format, packet.get());
            if (ret < 0) {
                if (ret == AVERROR_EOF) {
                    playing = false;
                    ended = true;
                    if (audio_playback && audio_playback->client) audio_playback->client->Stop();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            if (packet->stream_index == video_stream_idx) {
                if (avcodec_send_packet(video_codec.get(), packet.get()) >= 0) {
                    while (avcodec_receive_frame(video_codec.get(), frame.get()) >= 0) {
                        AVRational tb = format->streams[video_stream_idx]->time_base;
                        double pts = 0.0;
                        if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            pts = frame->best_effort_timestamp * av_q2d(tb);
                        } else if (frame->pts != AV_NOPTS_VALUE) {
                            pts = frame->pts * av_q2d(tb);
                        }

                        if (playing) {
                            double master_time = clock_start_pts + (qpc_100ns() - clock_start_qpc) / 10'000'000.0;
                            double diff = pts - master_time;
                            if (diff > 0.002 && diff < 0.5) {
                                pacer.sleep_for(std::chrono::duration<double>(diff));
                            }
                        }

                        publish_frame(frame.get(), pts);
                        current_pts_sec = pts;

                        if (seek_requested || !playing || stop_worker) break;
                    }
                }
            } else if (packet->stream_index == audio_stream_idx && audio_codec && audio_playback && audio_playback->ready) {
                if (avcodec_send_packet(audio_codec.get(), packet.get()) >= 0) {
                    while (avcodec_receive_frame(audio_codec.get(), frame.get()) >= 0) {
                        if (playing) {
                            audio_playback->write(frame.get());
                        }
                    }
                }
            }
            av_packet_unref(packet.get());
        }
    }
};

static AVPixelFormat prefer_d3d11(AVCodecContext* codec, const AVPixelFormat* formats) {
    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format)
        if (*format == AV_PIX_FMT_D3D11) return *format;
    return avcodec_default_get_format(codec, formats);
}

// The decoder FFmpeg prefers for a codec can be software-only and ignore hw_device_ctx (libdav1d for AV1),
// so look for one that has a D3D11VA configuration (the native av1, h264, hevc decoders).
static const AVCodec* d3d11_decoder(AVCodecID id) {
    void* it = nullptr;
    while (const AVCodec* codec = av_codec_iterate(&it)) {
        if (codec->id != id || !av_codec_is_decoder(codec)) continue;
        for (int i = 0; const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i); ++i)
            if (config->device_type == AV_HWDEVICE_TYPE_D3D11VA && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                return codec;
    }
    return nullptr;
}

// True when the decoder outputs a D3D11 frame for this file on this GPU. A GPU without the codec's decode profile
// makes the native av1 decoder fail outright (it has no software path), so this is checked before playback.
static bool decodes_on_gpu(const std::string& filename, int stream, const AVCodec* decoder, AVBufferRef* gpu) {
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, filename.c_str(), nullptr, nullptr) < 0) return false;
    bool ok = false;
    Codec codec(avcodec_alloc_context3(decoder));
    Packet packet(av_packet_alloc());
    Frame frame(av_frame_alloc());
    if (codec && packet && frame && avformat_find_stream_info(format, nullptr) >= 0 && stream < static_cast<int>(format->nb_streams) &&
        avcodec_parameters_to_context(codec.get(), format->streams[stream]->codecpar) >= 0) {
        codec->hw_device_ctx = av_buffer_ref(gpu);
        codec->get_format = prefer_d3d11;
        codec->thread_count = 1;
        if (codec->hw_device_ctx && avcodec_open2(codec.get(), decoder, nullptr) >= 0) {
            for (int read = 0; read < 256 && av_read_frame(format, packet.get()) >= 0; ++read) {
                int sent = packet->stream_index == stream ? avcodec_send_packet(codec.get(), packet.get()) : 0;
                av_packet_unref(packet.get());
                if (sent < 0 && sent != AVERROR(EAGAIN)) break;
                int got = avcodec_receive_frame(codec.get(), frame.get());
                if (got == 0) { ok = frame->format == AV_PIX_FMT_D3D11; break; }
                if (got != AVERROR(EAGAIN)) break;
            }
        }
    }
    avformat_close_input(&format);
    return ok;
}

hr_player* player_open(const wchar_t* path, int32_t* width, int32_t* height, double* duration) {
    if (!path || !width || !height || !duration) throw std::runtime_error("Invalid player arguments.");
    Apartment apartment; // COM for the WASAPI device below: Studio opens clips on a thread-pool thread.
    auto player = std::make_unique<PlayerImpl>();
    std::string filename = utf8(path);

    avcheck(avformat_open_input(&player->format, filename.c_str(), nullptr, nullptr), "Open player media");
    avcheck(avformat_find_stream_info(player->format, nullptr), "Read stream info");

    const AVCodec* v_decoder = nullptr;
    player->video_stream_idx = av_find_best_stream(player->format, AVMEDIA_TYPE_VIDEO, -1, -1, &v_decoder, 0);
    avcheck(player->video_stream_idx, "Find video stream");

    // Decode on the GPU through D3D11VA when a decoder for this codec really does on this GPU; otherwise use the
    // software decoder with all threads. The seek preview below always uses the software decoder.
    const AVCodec* sw_decoder = v_decoder;
    AVBufferRef* gpu = nullptr;
    const AVCodec* hw_decoder = d3d11_decoder(player->format->streams[player->video_stream_idx]->codecpar->codec_id);
    if (hw_decoder && av_hwdevice_ctx_create(&gpu, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) >= 0 &&
        !decodes_on_gpu(filename, player->video_stream_idx, hw_decoder, gpu))
        av_buffer_unref(&gpu);
    if (gpu) v_decoder = hw_decoder;

    player->video_codec = Codec(avcodec_alloc_context3(v_decoder));
    if (!player->video_codec) { av_buffer_unref(&gpu); throw std::bad_alloc(); }
    avcheck(avcodec_parameters_to_context(player->video_codec.get(), player->format->streams[player->video_stream_idx]->codecpar), "Configure video decoder");
    if (gpu) {
        player->video_codec->hw_device_ctx = gpu; // The codec context takes this reference.
        player->video_codec->get_format = prefer_d3d11;
        player->video_codec->thread_count = 1;     // Hardware decoding does not benefit from frame threads.
    } else {
        player->video_codec->thread_count = 0;     // Software decoding: let FFmpeg pick the thread count.
    }
    avcheck(avcodec_open2(player->video_codec.get(), v_decoder, nullptr), "Open video decoder");

    if (avformat_open_input(&player->preview_format, filename.c_str(), nullptr, nullptr) >= 0) {
        if (avformat_find_stream_info(player->preview_format, nullptr) >= 0) {
            player->preview_codec = Codec(avcodec_alloc_context3(sw_decoder));
            if (player->preview_codec) {
                avcodec_parameters_to_context(player->preview_codec.get(), player->preview_format->streams[player->video_stream_idx]->codecpar);
                player->preview_codec->thread_count = 2;
                avcodec_open2(player->preview_codec.get(), sw_decoder, nullptr);
            }
        }
    }

    const AVCodec* a_decoder = nullptr;
    player->audio_stream_idx = av_find_best_stream(player->format, AVMEDIA_TYPE_AUDIO, -1, -1, &a_decoder, 0);
    if (player->audio_stream_idx >= 0 && a_decoder) {
        player->audio_codec = Codec(avcodec_alloc_context3(a_decoder));
        if (player->audio_codec) {
            if (avcodec_parameters_to_context(player->audio_codec.get(), player->format->streams[player->audio_stream_idx]->codecpar) >= 0) {
                if (avcodec_open2(player->audio_codec.get(), a_decoder, nullptr) >= 0) {
                    player->audio_playback = std::make_unique<AudioPlayback>(player->audio_codec.get());
                    if (player->audio_playback) player->audio_playback->set_volume(player->volume.load());
                }
            }
        }
    }

    player->crop = container_crop(player->format->streams[player->video_stream_idx]->codecpar);
    int raw_w = cropped_width(player->crop, player->video_codec->width);
    int raw_h = cropped_height(player->crop, player->video_codec->height);
    if (raw_w < 2 || raw_h < 2) throw std::runtime_error("Invalid video dimensions.");

    player->out_width = raw_w;
    player->out_height = raw_h;
    if (player->out_width > 1920) {
        player->out_height = std::max(2, static_cast<int>(av_rescale(player->out_height, 1920, player->out_width)));
        player->out_width = 1920;
        player->out_height = (player->out_height / 2) * 2;
    }
    player->out_stride = player->out_width * 4;
    player->frame_bgra.resize(static_cast<size_t>(player->out_stride) * player->out_height, 0);


    if (player->format->duration > 0) {
        player->duration_sec = static_cast<double>(player->format->duration) / AV_TIME_BASE;
    } else {
        auto* stream = player->format->streams[player->video_stream_idx];
        if (stream->duration > 0) player->duration_sec = stream->duration * av_q2d(stream->time_base);
    }

    AVRational r_fps = player->format->streams[player->video_stream_idx]->r_frame_rate;
    player->fps = (r_fps.den > 0 && r_fps.num > 0) ? av_q2d(r_fps) : 60.0;

    *width = player->out_width;
    *height = player->out_height;
    *duration = player->duration_sec;

    // Decode initial frame
    player->perform_seek(0.0);
    player->start_worker();

    return reinterpret_cast<hr_player*>(player.release());
}

void player_close(hr_player* ptr) {
    delete reinterpret_cast<PlayerImpl*>(ptr);
}

void player_seek(hr_player* ptr, double seconds);

void player_play(hr_player* ptr) {
    if (!ptr) return;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    // perform_seek shares the demuxer and decoders with the decode loop, so only the worker may run it.
    if (player->ended) player_seek(ptr, 0.0);
    // A seek still running on the worker (player_seek waits at most 300 ms) restarts the clock itself when it
    // lands; starting it here from the pre-seek position would pace playback from the wrong point.
    if (player->seek_done_gen.load() == player->seek_requested_gen.load()) {
        player->clock_start_qpc = qpc_100ns();
        player->clock_start_pts = player->current_pts_sec.load();
    }
    { std::lock_guard<std::mutex> lock(player->cv_mutex); player->playing = true; }
    if (player->audio_playback && player->audio_playback->client) player->audio_playback->client->Start();
    player->cv.notify_one();
}

void player_pause(hr_player* ptr) {
    if (!ptr) return;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    player->playing = false;
    if (player->audio_playback && player->audio_playback->client) player->audio_playback->client->Stop();
}

void player_seek(hr_player* ptr, double seconds) {
    if (!ptr) return;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    std::unique_lock<std::mutex> lock(player->seek_mutex);
    const uint64_t mine = ++player->seek_requested_gen;
    player->seek_target_sec = seconds;
    { std::lock_guard<std::mutex> wake(player->cv_mutex); player->seek_requested = true; }
    player->cv.notify_one();
    // A newer seek that lands first counts too: it replaced this one's target.
    player->seek_done_cv.wait_for(lock, std::chrono::milliseconds(300), [&] { return player->seek_done_gen.load() >= mine; });
}

void player_get_state(hr_player* ptr, int32_t* is_playing, int32_t* is_ended, double* current_pts) {
    if (!ptr) return;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    if (is_playing) *is_playing = player->playing.load() ? 1 : 0;
    if (is_ended) *is_ended = player->ended.load() ? 1 : 0;
    if (current_pts) *current_pts = player->current_pts_sec.load();
}

void player_read_frame(hr_player* ptr, uint8_t* buffer, int32_t stride, int32_t width, int32_t height, int32_t* updated, double* pts) {
    if (!ptr || !buffer || !updated || !pts) return;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    *updated = 0;
    std::lock_guard<std::mutex> lock(player->frame_mutex);
    *pts = player->frame_pts;
    if (player->has_new_frame && width == player->out_width && height == player->out_height && stride == player->out_stride) {
        memcpy(buffer, player->frame_bgra.data(), player->frame_bgra.size());
        *updated = 1;
        player->has_new_frame = false;
    }
}

void player_preview(hr_player* ptr, double seconds, int32_t max_width,
                    uint8_t** pixels, int32_t* width, int32_t* height, int32_t* stride) {
    if (!ptr || !pixels || !width || !height || !stride || max_width < 32 || max_width > 1920)
        throw std::runtime_error("Invalid preview arguments.");
    *pixels = nullptr;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    if (!player) throw std::runtime_error("Null player.");
    if (player->stop_worker.load()) throw std::runtime_error("Player closing.");

    std::lock_guard<std::mutex> lock(player->preview_mutex);
    if (player->stop_worker.load() || !player->preview_format || !player->preview_codec)
        throw std::runtime_error("Preview decoder not available.");

    AVRational tb = player->preview_format->streams[player->video_stream_idx]->time_base;
    int64_t ts = static_cast<int64_t>(seconds / av_q2d(tb));
    int seek_flags = (seconds <= 0.05) ? (AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY) : AVSEEK_FLAG_BACKWARD;
    av_seek_frame(player->preview_format, player->video_stream_idx, (seconds <= 0.05 ? 0 : ts), seek_flags);
    avcodec_flush_buffers(player->preview_codec.get());

    auto packet = make_packet();
    auto frame = make_frame();
    auto best_frame = make_frame();
    double best_diff = 1e9;
    bool decoded = false;

    for (int attempts = 0; attempts < 250 && !player->stop_worker.load() && av_read_frame(player->preview_format, packet.get()) >= 0; ++attempts) {
        if (packet->stream_index == player->video_stream_idx) {
            if (avcodec_send_packet(player->preview_codec.get(), packet.get()) >= 0) {
                while (avcodec_receive_frame(player->preview_codec.get(), frame.get()) >= 0) {
                    double pts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                        ? frame->best_effort_timestamp * av_q2d(tb)
                        : (frame->pts != AV_NOPTS_VALUE ? frame->pts * av_q2d(tb) : seconds);

                    double diff = std::abs(pts - seconds);
                    if (diff < best_diff) {
                        best_diff = diff;
                        av_frame_unref(best_frame.get());
                        av_frame_ref(best_frame.get(), frame.get());
                        decoded = true;
                    }

                    if (diff < 0.08 || pts > seconds + 0.1) {
                        break;
                    }
                }
                if (decoded && (best_diff < 0.08 || attempts > 80)) {
                    av_packet_unref(packet.get());
                    break;
                }
            }
        }
        av_packet_unref(packet.get());
    }

    if (!decoded || best_frame->width < 1 || best_frame->height < 1) throw std::runtime_error("No decodable preview frame.");
    apply_crop(best_frame.get(), player->crop);

    *width = std::min(max_width, best_frame->width);
    *height = std::max(1, static_cast<int>(av_rescale(best_frame->height, *width, best_frame->width)));
    *stride = *width * 4;

    SwsContext* scaler = sws_getContext(best_frame->width, best_frame->height, static_cast<AVPixelFormat>(best_frame->format),
                                        *width, *height, AV_PIX_FMT_BGRA, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!scaler) throw std::runtime_error("Preview scaler unavailable.");

    auto* output = static_cast<uint8_t*>(av_malloc(static_cast<size_t>(*stride) * *height));
    if (!output) { sws_freeContext(scaler); throw std::bad_alloc(); }
    uint8_t* planes[]{output, nullptr, nullptr, nullptr};
    int lines[]{*stride, 0, 0, 0};
    int res = sws_scale(scaler, best_frame->data, best_frame->linesize, 0, best_frame->height, planes, lines);
    sws_freeContext(scaler);
    if (res <= 0) { av_free(output); throw std::runtime_error("Preview conversion failed."); }
    *pixels = output;
}

void player_set_volume(hr_player* ptr, float volume) {
    if (!ptr) return;
    auto* player = reinterpret_cast<PlayerImpl*>(ptr);
    float clamped = std::clamp(volume, 0.0f, 1.0f);
    player->volume.store(clamped);
    if (player->audio_playback) {
        player->audio_playback->set_volume(clamped);
    }
}

} // namespace hr
