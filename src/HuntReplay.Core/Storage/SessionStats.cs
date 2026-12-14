namespace HuntReplay.Core.Storage;

/// <summary>What happened in one game session, counted from the clips Studio recorded in it.</summary>
public sealed record SessionStats(ClipGroup Session, int Kills, int Downs, int MultiKills, int Clips)
{
    /// <summary>A fragment saved from the player: a copy of a moment already counted in its source clip.</summary>
    public static bool IsDerived(ClipMetadata clip) => clip.EventTag == "TRIMMED";

    /// <summary>
    /// The newest session, or null when there is none. Fragments are left out before grouping, so they neither add
    /// events nor stretch the session to the time they were cut.
    /// </summary>
    public static SessionStats? Latest(IEnumerable<ClipMetadata> clips)
    {
        var recorded = clips.Where(c => !IsDerived(c)).ToList();
        var placements = ClipGrouping.Build(recorded);
        if (placements.Count == 0) return null;
        var session = placements.Values.Select(p => p.Session).MaxBy(s => s.End)!;
        var inSession = recorded.Where(c => placements[c.Id].Session == session).ToList();
        return new(session,
            Kills: inSession.Sum(c => c.Events.Count(e => e == "HUNTER_KILLED")),
            Downs: inSession.Sum(c => c.Events.Count(e => e == "PLAYER_DOWNED")),
            MultiKills: inSession.Count(c => c.EventTag.StartsWith("MULTI_KILL", StringComparison.Ordinal)),
            Clips: inSession.Count);
    }
}
