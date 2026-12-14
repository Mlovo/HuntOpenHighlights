using HuntReplay.App.Services;

namespace HuntReplay.App.ViewModels;

/// <summary>A number of the last session against the session before it: an arrow with the difference, and its tone.</summary>
/// <param name="Tone">Good, Bad or Neutral; picks the colour on the Overview.</param>
internal sealed record StatChange(string Text, string Tone, string Tooltip)
{
    /// <param name="higherIsBetter">True when more is good, false when more is bad, null when neither (matches, clips).</param>
    /// <returns>Null when there is no earlier session to compare with.</returns>
    public static StatChange? Compare(int now, int? before, bool? higherIsBetter)
    {
        if (before is not { } previous) return null;
        int difference = now - previous;
        string tone = difference == 0 || higherIsBetter is null ? "Neutral" : (difference > 0) == higherIsBetter ? "Good" : "Bad";
        string text = difference > 0 ? $"▲ {difference}" : difference < 0 ? $"▼ {-difference}" : "=";
        return new(text, tone, LocalizationService.Instance.Format("Dash.PreviousSession", previous));
    }
}
