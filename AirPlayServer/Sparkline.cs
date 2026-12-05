using System;
using System.Windows;
using System.Windows.Media;

namespace AirPlayServer;

// A line over one of the receiver's 30-second histories.
internal sealed class Sparkline : FrameworkElement
{
    public static readonly DependencyProperty StrokeProperty = DependencyProperty.Register(
        nameof(Stroke), typeof(Brush), typeof(Sparkline),
        new FrameworkPropertyMetadata(Brushes.Gray, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty GuideStrokeProperty = DependencyProperty.Register(
        nameof(GuideStroke), typeof(Brush), typeof(Sparkline),
        new FrameworkPropertyMetadata(Brushes.Gray, FrameworkPropertyMetadataOptions.AffectsRender));

    private float[] values = [];
    private int oldestIndex;

    public Brush Stroke
    {
        get => (Brush)GetValue(StrokeProperty);
        set => SetValue(StrokeProperty, value);
    }

    public Brush GuideStroke
    {
        get => (Brush)GetValue(GuideStrokeProperty);
        set => SetValue(GuideStrokeProperty, value);
    }

    public double Maximum { get; set; } = 1;

    // Draws a reference line at this value; NaN for none.
    public double Guide { get; set; } = double.NaN;

    public void SetValues(float[] history, int oldest)
    {
        values = history;
        // The index comes from outside; keep it inside the array whatever it is.
        oldestIndex = history.Length > 0 ? (oldest % history.Length + history.Length) % history.Length : 0;
        InvalidateVisual();
    }

    protected override void OnRender(DrawingContext drawingContext)
    {
        double width = ActualWidth;
        double height = ActualHeight;
        double maximum = Maximum;
        // Also false for NaN: without a positive scale there is nothing to draw.
        if (!(maximum > 0))
        {
            return;
        }

        if (Guide >= 0 && Guide <= maximum)
        {
            double y = height - Guide / maximum * height;
            drawingContext.DrawLine(Frozen(new Pen(GuideStroke, 1) { DashStyle = DashStyles.Dash }),
                new Point(0, y), new Point(width, y));
        }

        int count = values.Length;
        if (count < 2)
        {
            return;
        }
        StreamGeometry geometry = new();
        using (StreamGeometryContext context = geometry.Open())
        {
            double step = width / (count - 1);
            for (int i = 0; i < count; i++)
            {
                float sample = values[(oldestIndex + i) % count];
                double value = float.IsFinite(sample) ? Math.Clamp(sample / maximum, 0, 1) : 0;
                Point point = new(step * i, height - value * height);
                if (i == 0)
                {
                    context.BeginFigure(point, false, false);
                }
                else
                {
                    context.LineTo(point, true, true);
                }
            }
        }
        geometry.Freeze();
        drawingContext.DrawGeometry(null, Frozen(new Pen(Stroke, 1.5) { LineJoin = PenLineJoin.Round }), geometry);
    }

    // A frozen pen is drawn without change tracking. A brush that is animated
    // or bound cannot be frozen, and neither can a pen that uses it.
    private static Pen Frozen(Pen pen)
    {
        if (pen.CanFreeze)
        {
            pen.Freeze();
        }
        return pen;
    }
}
