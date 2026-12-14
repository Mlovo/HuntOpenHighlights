using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace HuntReplay.App.Controls;

/// <summary>
/// A Border that clips its child to its rounded inner edge. WPF clips nothing to CornerRadius, so a picture, a video
/// or a child with its own background drew square corners over the outline where it curves.
/// </summary>
public sealed class ClipBorder : Border
{
    protected override Size ArrangeOverride(Size finalSize)
    {
        var size = base.ArrangeOverride(finalSize);
        if (Child is not { } child) return size;
        Thickness t = BorderThickness, p = Padding;
        var inner = new Rect(t.Left, t.Top, Math.Max(0, size.Width - t.Left - t.Right), Math.Max(0, size.Height - t.Top - t.Bottom));
        // The child's coordinates start inside the outline and the padding.
        inner.Offset(-(t.Left + p.Left), -(t.Top + p.Top));
        child.Clip = RoundedRect(inner, CornerRadius);
        return size;
    }

    /// <summary>A rectangle with its own radius per corner; each radius is capped at half the shorter side.</summary>
    internal static Geometry RoundedRect(Rect r, CornerRadius radius)
    {
        double max = Math.Min(r.Width, r.Height) / 2;
        double tl = Math.Min(radius.TopLeft, max), tr = Math.Min(radius.TopRight, max),
            br = Math.Min(radius.BottomRight, max), bl = Math.Min(radius.BottomLeft, max);
        var geometry = new StreamGeometry();
        using (var g = geometry.Open())
        {
            g.BeginFigure(new Point(r.Left + tl, r.Top), true, true);
            g.LineTo(new Point(r.Right - tr, r.Top), false, false);
            if (tr > 0) g.ArcTo(new Point(r.Right, r.Top + tr), new Size(tr, tr), 0, false, SweepDirection.Clockwise, false, false);
            g.LineTo(new Point(r.Right, r.Bottom - br), false, false);
            if (br > 0) g.ArcTo(new Point(r.Right - br, r.Bottom), new Size(br, br), 0, false, SweepDirection.Clockwise, false, false);
            g.LineTo(new Point(r.Left + bl, r.Bottom), false, false);
            if (bl > 0) g.ArcTo(new Point(r.Left, r.Bottom - bl), new Size(bl, bl), 0, false, SweepDirection.Clockwise, false, false);
            g.LineTo(new Point(r.Left, r.Top + tl), false, false);
            if (tl > 0) g.ArcTo(new Point(r.Left + tl, r.Top), new Size(tl, tl), 0, false, SweepDirection.Clockwise, false, false);
        }
        geometry.Freeze();
        return geometry;
    }
}
