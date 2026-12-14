namespace HuntReplay.Core.Storage;

/// <summary>A run of clips: a game session (one connection of the game to Studio) or a match inside it.</summary>
public sealed class ClipGroup
{
    /// <summary>Match number within its session, from 1; 0 for a run of manual saves outside any match. Sessions count from 1.</summary>
    public int Number { get; internal set; }
    public DateTimeOffset Start { get; internal set; }
    public DateTimeOffset End { get; internal set; }
    /// <summary>Matches in a session; unused on a match.</summary>
    public int Matches { get; internal set; }
    /// <summary>The run of fragments whose source clip is unknown or gone; it belongs to no session.</summary>
    public bool Fragments { get; internal set; }
    /// <summary>The run, inside a session, of edits joined from the whole session rather than one match.</summary>
    public bool SessionEdits { get; internal set; }
}

public sealed record ClipPlacement(ClipGroup Session, ClipGroup Match);

/// <summary>
/// Groups clips into sessions and matches from their records alone. A clip spans CreatedAt - Duration to CreatedAt.
/// Clips from 0.2.3 on carry the match key the protocol gave them and when the session and match began, so a group starts
/// there rather than at its first clip; older clips fall back to the SDK group id, time gaps and the first clip.
/// A group ends with its last clip: Studio learns that a match closed only after its clips are saved.
/// Manual saves join whatever session and match they were made in.
/// Fragments cut in the player never move a group's times: one goes with its source clip, the rest share one run.
/// </summary>
public static class ClipGrouping
{
    public static readonly TimeSpan SessionGap = TimeSpan.FromMinutes(30);
    public static readonly TimeSpan LegacyMatchGap = TimeSpan.FromMinutes(20);

    /// <summary>GroupId of an edit joined from a whole session: it is filed beside the matches, not in the first one.</summary>
    public const string SessionEditGroup = "session-edit";

    /// <summary>A fragment saved from the player or an edit joined from clips: copies of moments already in other clips.</summary>
    public static bool IsDerived(ClipMetadata clip) => clip.EventTag is "TRIMMED" or "MONTAGE";

    public static IReadOnlyDictionary<Guid, ClipPlacement> Build(IEnumerable<ClipMetadata> clips)
    {
        var all = clips as IReadOnlyCollection<ClipMetadata> ?? clips.ToList();
        var result = new Dictionary<Guid, ClipPlacement>();
        ClipGroup? session = null, match = null;
        string? sessionKey = null, matchKey = null;
        int sessions = 0;
        DateTimeOffset lastEnd = default;
        foreach (var clip in all.Where(c => !IsDerived(c)).OrderBy(StartOf).ThenBy(c => c.CreatedAt))
        {
            var start = StartOf(clip);
            var end = clip.CreatedAt;
            var (clipSession, clipMatch, legacy) = Keys(clip);
            // Known keys decide alone: a quiet match can leave far more than SessionGap between two clips of one session.
            if (session is null || (clipSession is not null && sessionKey is not null
                    ? clipSession != sessionKey
                    : start - lastEnd > SessionGap))
            {
                session = new ClipGroup { Number = ++sessions, Start = start, End = end };
                match = null; sessionKey = null; matchKey = null;
            }
            sessionKey ??= clipSession;
            if (match is null || clipMatch is not null && matchKey is not null &&
                (clipMatch != matchKey || legacy && start - lastEnd > LegacyMatchGap))
            {
                match = new ClipGroup { Start = start, End = end };
                matchKey = null;
            }
            if (clipMatch is not null && matchKey is null)
            {
                // The first event of a match also claims the manual saves just before it.
                matchKey = clipMatch;
                match.Number = ++session.Matches;
            }
            if (start < match.Start) match.Start = start;
            if (clip.MatchStartedAt is { } matchStart && matchStart < match.Start) match.Start = matchStart;
            if (clip.SessionStartedAt is { } sessionStart && sessionStart < session.Start) session.Start = sessionStart;
            if (match.Start < session.Start) session.Start = match.Start;
            if (end > match.End) match.End = end;
            if (end > session.End) session.End = end;
            if (end > lastEnd) lastEnd = end;
            result[clip.Id] = new(session, match);
        }
        ClipPlacement? loose = null;
        var sessionEdits = new Dictionary<ClipGroup, ClipGroup>();
        // Oldest first, so a fragment of a fragment finds its source already placed.
        foreach (var clip in all.Where(IsDerived).OrderBy(c => c.CreatedAt))
        {
            if (clip.SourceId is { } source && result.TryGetValue(source, out var place))
            {
                if (clip.GroupId == SessionEditGroup && !place.Session.Fragments)
                {
                    if (!sessionEdits.TryGetValue(place.Session, out var edits))
                        sessionEdits[place.Session] = edits = new ClipGroup { SessionEdits = true, Start = place.Session.Start, End = place.Session.End };
                    place = new(place.Session, edits);
                }
                result[clip.Id] = place;
                continue;
            }
            var (start, end) = (StartOf(clip), clip.CreatedAt);
            loose ??= new(new ClipGroup { Fragments = true, Start = start, End = end }, new ClipGroup { Fragments = true, Start = start, End = end });
            foreach (var group in new[] { loose.Session, loose.Match })
            {
                if (start < group.Start) group.Start = start;
                if (end > group.End) group.End = end;
            }
            result[clip.Id] = loose;
        }
        return result;
    }

    private static DateTimeOffset StartOf(ClipMetadata clip) =>
        clip.CreatedAt - TimeSpan.FromSeconds(Math.Clamp(clip.DurationSeconds, 0, 3600));

    /// <returns>Session key, match key (null for a manual save) and whether the match key comes from an older record.</returns>
    private static (string? Session, string? Match, bool Legacy) Keys(ClipMetadata clip)
    {
        if (clip.SessionId == "manual" || clip.GroupId == "manual") return (null, null, false);
        var colon = clip.SessionId.IndexOf(':');
        if (colon > 0) return (clip.SessionId[..colon], clip.SessionId, false);
        return (null, clip.GroupId.Length == 0 ? null : "group:" + clip.GroupId, true);
    }
}
