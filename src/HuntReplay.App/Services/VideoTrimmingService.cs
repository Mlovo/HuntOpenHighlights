using HuntReplay.App.Interop;
using HuntReplay.Core.Localization;
using HuntReplay.Core.Storage;

namespace HuntReplay.App.Services;

/// <summary>
/// Trims a clip between two timestamps with the HuntReplay.Media.dll engine, without modifying the source.
/// accurate re-encodes the cut boundaries; otherwise packets are stream-copied. Progress reports values in [0, 1].
/// </summary>
public sealed class VideoTrimmingService
{
    public static VideoTrimmingService Instance { get; } = new();

    public async Task<string> TrimVideoAsync(
        string sourcePath,
        string targetPath,
        double startSeconds,
        double endSeconds,
        bool accurate = false,
        IProgress<double>? progress = null,
        CancellationToken cancellationToken = default)
    {
        if (string.IsNullOrWhiteSpace(sourcePath))
            throw new ArgumentException(Text.Get("Trim.SourceEmpty"), nameof(sourcePath));
        if (string.IsNullOrWhiteSpace(targetPath))
            throw new ArgumentException(Text.Get("Trim.TargetEmpty"), nameof(targetPath));

        if (!double.IsFinite(startSeconds))
            throw new ArgumentException(Text.Get("Trim.StartInvalid"), nameof(startSeconds));
        if (!double.IsFinite(endSeconds))
            throw new ArgumentException(Text.Get("Trim.EndInvalid"), nameof(endSeconds));

        string fullSource = Path.GetFullPath(sourcePath);
        string fullTarget = Path.GetFullPath(targetPath);

        if (!File.Exists(fullSource))
            throw new FileNotFoundException(Text.Get("Trim.SourceMissing"), fullSource);

        if (string.Equals(fullSource, fullTarget, StringComparison.OrdinalIgnoreCase))
            throw new InvalidOperationException(Text.Get("Trim.TargetIsSource"));

        if (startSeconds < 0.0)
            throw new ArgumentOutOfRangeException(nameof(startSeconds), Text.Get("Trim.StartNegative"));

        if (endSeconds <= startSeconds)
            throw new ArgumentException(Text.Get("Trim.EndBeforeStart"), nameof(endSeconds));

        if (endSeconds - startSeconds < 0.5)
            throw new InvalidOperationException(Text.Get("Trim.TooShort"));

        string? targetDir = Path.GetDirectoryName(fullTarget);
        if (!string.IsNullOrEmpty(targetDir) && !Directory.Exists(targetDir))
        {
            Directory.CreateDirectory(targetDir);
        }

        cancellationToken.ThrowIfCancellationRequested();

        return await Task.Run(() =>
        {
            cancellationToken.ThrowIfCancellationRequested();
            RuntimeAssets.EnsureLoaded();

            NativeMethods.hr_trim_progress_callback progressCallback = (IntPtr _, double progressValue) =>
            {
                try
                {
                    progress?.Report(Math.Clamp(progressValue, 0.0, 1.0));
                }
                catch
                {
                }
                return cancellationToken.IsCancellationRequested ? 1 : 0;
            };

            // The engine deletes its output on any failure, so it never writes to the chosen path directly:
            // a file the user agreed to overwrite is replaced only by a finished fragment.
            string temp = fullTarget + "." + Guid.NewGuid().ToString("N")[..8] + ".partial.mp4";
            int result;
            try
            {
                result = NativeMethods.hr_trim(
                    fullSource,
                    temp,
                    startSeconds,
                    endSeconds,
                    accurate ? 1 : 0,
                    progressCallback,
                    IntPtr.Zero);
            }
            finally
            {
                GC.KeepAlive(progressCallback);
            }

            try
            {
                if (cancellationToken.IsCancellationRequested)
                    throw new OperationCanceledException(cancellationToken);

                if (result < 0)
                {
                    string? nativeError = NativeMethods.GetLastError();
                    string message = !string.IsNullOrWhiteSpace(nativeError)
                        ? nativeError
                        : Text.Get("Trim.EngineError");
                    throw new InvalidOperationException(message);
                }

                if (!File.Exists(temp))
                {
                    throw new IOException(Text.Get("Trim.OutputMissing"));
                }

                File.Move(temp, fullTarget, overwrite: true);
            }
            finally
            {
                TryCleanupFile(temp);
            }

            progress?.Report(1.0);
            return fullTarget;
        }, cancellationToken);
    }

    /// <summary>
    /// Joins segments of clips end to end into <paramref name="targetPath"/> by stream copy. Like a trim, the engine
    /// writes a temporary file, so the target appears only when the whole join succeeded.
    /// </summary>
    /// <returns>Where each segment really starts in its clip: the last keyframe at or before the requested start.</returns>
    public Task<double[]> ConcatAsync(IReadOnlyList<JoinSegment> segments, string targetPath,
        IProgress<double>? progress = null, CancellationToken cancellationToken = default)
    {
        if (segments.Count < 2) throw new ArgumentException(Text.Get("Concat.TooFew"), nameof(segments));
        return JoinAsync(segments, targetPath, progress, cancellationToken,
            (paths, starts, ends, temp, used, callback) => NativeMethods.hr_concat(paths, starts, ends, paths.Length, temp, used, callback, IntPtr.Zero));
    }

    /// <summary>
    /// Like <see cref="ConcatAsync"/>, but re-encodes to a <paramref name="width"/> x <paramref name="height"/> H.264
    /// video from the centre of each frame (1080 x 1920 for TikTok). Segments start at their exact frame.
    /// </summary>
    public Task<double[]> ReelAsync(IReadOnlyList<JoinSegment> segments, string targetPath, int width, int height,
        IProgress<double>? progress = null, CancellationToken cancellationToken = default)
    {
        if (segments.Count < 1) throw new ArgumentException(Text.Get("Concat.TooFew"), nameof(segments));
        return JoinAsync(segments, targetPath, progress, cancellationToken,
            (paths, starts, ends, temp, used, callback) => NativeMethods.hr_reel(paths, starts, ends, paths.Length, temp, width, height, used, callback, IntPtr.Zero));
    }

    /// <summary>
    /// Re-encodes <paramref name="seconds"/> of one clip to H.264 at no more than <paramref name="videoBitrate"/> and
    /// <paramref name="maxHeight"/> lines, keeping the picture's shape, so it fits an upload limit.
    /// </summary>
    public Task CompressAsync(string sourcePath, double seconds, string targetPath, int maxHeight, long videoBitrate,
        IProgress<double>? progress = null, CancellationToken cancellationToken = default) =>
        JoinAsync([new JoinSegment(sourcePath, 0, seconds)], targetPath, progress, cancellationToken,
            (paths, starts, ends, temp, _, callback) => NativeMethods.hr_compress(paths[0], starts[0], ends[0], temp, maxHeight, videoBitrate, callback, IntPtr.Zero));

    private delegate int NativeJoin(string[] paths, double[] starts, double[] ends, string temp, double[] used, NativeMethods.hr_trim_progress_callback callback);

    private static async Task<double[]> JoinAsync(IReadOnlyList<JoinSegment> segments, string targetPath,
        IProgress<double>? progress, CancellationToken cancellationToken, NativeJoin join)
    {
        var sources = segments.Select(s => Path.GetFullPath(s.Path)).ToArray();
        foreach (var source in sources.Distinct(StringComparer.OrdinalIgnoreCase))
            if (!File.Exists(source)) throw new FileNotFoundException(Text.Get("Trim.SourceMissing"), source);
        string fullTarget = Path.GetFullPath(targetPath);
        var used = new double[segments.Count];
        await Task.Run(() =>
        {
            cancellationToken.ThrowIfCancellationRequested();
            RuntimeAssets.EnsureLoaded();
            NativeMethods.hr_trim_progress_callback callback = (_, value) =>
            {
                try { progress?.Report(Math.Clamp(value, 0.0, 1.0)); } catch { }
                return cancellationToken.IsCancellationRequested ? 1 : 0;
            };
            string temp = fullTarget + "." + Guid.NewGuid().ToString("N")[..8] + ".partial.mp4";
            try
            {
                int result;
                try { result = join(sources, segments.Select(s => s.Start).ToArray(), segments.Select(s => s.End).ToArray(), temp, used, callback); }
                finally { GC.KeepAlive(callback); }
                cancellationToken.ThrowIfCancellationRequested();
                NativeMethods.Check(result);
                File.Move(temp, fullTarget);
            }
            finally { TryCleanupFile(temp); }
        }, cancellationToken).ConfigureAwait(false);
        return used;
    }

    /// <summary>
    /// Generates a non-colliding default target path formatted as `<Source>_trimmed.mp4`.
    /// </summary>
    public static string GenerateDefaultTargetPath(string sourcePath)
    {
        string dir = Path.GetDirectoryName(sourcePath) ?? "";
        string nameWithoutExt = Path.GetFileNameWithoutExtension(sourcePath);
        string ext = Path.GetExtension(sourcePath);
        if (string.IsNullOrEmpty(ext)) ext = ".mp4";

        string candidate = Path.Combine(dir, $"{nameWithoutExt}_trimmed{ext}");
        if (!File.Exists(candidate)) return candidate;

        for (int i = 1; i < 1000; i++)
        {
            candidate = Path.Combine(dir, $"{nameWithoutExt}_trimmed_{i}{ext}");
            if (!File.Exists(candidate)) return candidate;
        }

        return Path.Combine(dir, $"{nameWithoutExt}_trimmed_{Guid.NewGuid().ToString("N")[..8]}{ext}");
    }

    private static void TryCleanupFile(string path)
    {
        try
        {
            if (File.Exists(path)) File.Delete(path);
        }
        catch
        {
        }
    }
}

/// <summary>
/// Helper utilities for formatting timestamps and calculating fine-tuning steps in player trimming controls.
/// </summary>
public static class VideoTrimmingFormatters
{
    public static string FormatTime(double seconds)
    {
        if (double.IsNaN(seconds) || seconds < 0.0) seconds = 0.0;
        var ts = TimeSpan.FromSeconds(seconds);
        if (ts.TotalHours >= 1.0)
        {
            return $"{(int)ts.TotalHours:D2}:{ts.Minutes:D2}:{ts.Seconds:D2}";
        }
        return $"{ts.Minutes:D2}:{ts.Seconds:D2}";
    }

    public static double StepTime(double current, double delta, double min, double max)
    {
        double stepped = Math.Round(current + delta, 3);
        return Math.Clamp(stepped, min, max);
    }
}
