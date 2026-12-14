namespace HuntReplay.Core.Storage;

/// <summary>What happened in one game session, counted from the clips Studio recorded in it.</summary>
public sealed record SessionStats(ClipGroup Session, int Kills, int Downs, int MultiKills, int Clips)
{
    /// <summary>The newest session, or null when there is none.</summary>
    public static SessionStats? Latest(IEnumerable<ClipMetadata> clips) => Sessions(clips).FirstOrDefault();

    /// <summary>
    /// Every session, newest first. Fragments are left out before grouping, so they neither add events nor stretch
    /// a session to the time they were cut.
    /// </summary>
    public static IReadOnlyList<SessionStats> Sessions(IEnumerable<ClipMetadata> clips)
    {
        var recorded = clips.Where(c => !ClipGrouping.IsDerived(c)).ToList();
        var placements = ClipGrouping.Build(recorded);
        return recorded.GroupBy(c => placements[c.Id].Session)
            .Select(g => new SessionStats(g.Key,
                Kills: g.Sum(c => c.Events.Count(e => e == "HUNTER_KILLED")),
                Downs: g.Sum(c => c.Events.Count(e => e == "PLAYER_DOWNED")),
                MultiKills: g.Count(c => c.EventTag.StartsWith("MULTI_KILL", StringComparison.Ordinal)),
                Clips: g.Count()))
            .OrderByDescending(s => s.Session.End).ToArray();
    }
}
