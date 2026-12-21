namespace HuntReplay.Core.Media;

/// <summary>
/// The notes the native sound inputs log (Source::sync in native/src/audio.cpp). A missing device is an error that
/// starts with the input's name ("Microphone is unavailable (no device); recording continues without it."). When the
/// input records again, its next note starts with the same name, and the error shown for it is out of date.
/// </summary>
public static class SoundDeviceNotes
{
    private const string Unavailable = " is unavailable (";

    /// <summary>True when <paramref name="note"/> says the input that <paramref name="problem"/> reported missing records again.</summary>
    public static bool Resolves(string problem, string note)
    {
        int name = problem.IndexOf(Unavailable, StringComparison.Ordinal);
        return name > 0 && note.StartsWith(problem[..name], StringComparison.Ordinal) && !note.Contains(Unavailable, StringComparison.Ordinal);
    }
}
