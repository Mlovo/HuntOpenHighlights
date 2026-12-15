namespace HuntReplay.Core.Media;

/// <summary>How to re-encode a clip so it fits a chat app's upload limit.</summary>
public static class ChatUpload
{
    /// <summary>Discord's upload limit without Nitro: 10 MB.</summary>
    public const long DiscordLimitBytes = 10_000_000;

    private const long AudioBitrate = 192_000;   // Studio's AAC track (audio.cpp).
    private const long MinVideoBitrate = 300_000; // Below this a game picture turns to mush: trim the clip first.
    private const long MaxVideoBitrate = 8_000_000; // More does not look better at 1080p in a chat window.

    /// <summary>Height limit and video bitrate for <paramref name="seconds"/> of video in <paramref name="limitBytes"/>,
    /// or null when the clip is too long to look good at that size.</summary>
    public static (int MaxHeight, long VideoBitrate)? Plan(double seconds, long limitBytes)
    {
        if (!(seconds > 0) || limitBytes <= 0) return null;
        // 15 % of the limit is left for the MP4 container and the GPU encoders, which overshoot the average by up to ~8 %.
        long video = Math.Min(MaxVideoBitrate, (long)(limitBytes * 8 * 0.85 / seconds) - AudioBitrate);
        if (video < MinVideoBitrate) return null;
        int height = video >= 2_500_000 ? 1080 : video >= 1_200_000 ? 720 : video >= 700_000 ? 540 : 360;
        return (height, video);
    }
}
