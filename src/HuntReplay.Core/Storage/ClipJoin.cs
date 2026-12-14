namespace HuntReplay.Core.Storage;

/// <summary>A piece of one clip that goes into a joined edit, in seconds of that clip.</summary>
public sealed record JoinSegment(string Path, double Start, double End);

/// <summary>What a joined edit keeps from each clip: the moments around its events, not the whole pre-roll.</summary>
public static class ClipJoin
{
    /// <summary>Seconds kept before each event: the fight that leads up to it.</summary>
    public const double Before = 8;
    /// <summary>Seconds kept after each event.</summary>
    public const double After = 3;
    /// <summary>A clip without event markers (a manual save, a record before 0.2.3) keeps this much of its end.</summary>
    public const double Unmarked = 15;

    /// <summary>The windows of one clip, in order; windows that overlap or touch become one.</summary>
    public static IReadOnlyList<JoinSegment> Segments(string path, ClipMetadata clip)
    {
        double duration = Math.Max(0, clip.DurationSeconds);
        var windows = clip.Markers.Length == 0
            ? [(Math.Max(0, duration - Unmarked), duration)]
            : clip.Markers.Select(m => m.Seconds).Order()
                .Select(at => (Start: Math.Max(0, at - Before), End: Math.Min(duration, at + After))).ToList();
        var merged = new List<JoinSegment>();
        foreach (var (start, end) in windows)
        {
            if (end - start < 0.5) continue; // A marker at the very end of a clip leaves nothing worth showing.
            if (merged.Count > 0 && start <= merged[^1].End) merged[^1] = merged[^1] with { End = Math.Max(merged[^1].End, end) };
            else merged.Add(new(path, start, end));
        }
        return merged;
    }
}
