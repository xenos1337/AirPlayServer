using System;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Threading;

namespace AirPlayServer;

public partial class PerfWindow : Window
{
    private const string NoValue = "--";

    private readonly DispatcherTimer timer;

    public PerfWindow()
    {
        InitializeComponent();
        timer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        timer.Tick += (_, _) => Refresh();
        Refresh();
        timer.Start();
    }

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        Win32.RemoveMinimizeAndMaximize(new WindowInteropHelper(this).Handle);
    }

    protected override void OnClosed(EventArgs e)
    {
        timer.Stop();
        base.OnClosed(e);
    }

    // A value the receiver has no reading for is shown as NoValue, not as zero.
    private unsafe void Refresh()
    {
        ApStats stats = Native.GetStats();
        // Without pacing there is no rate to aim for.
        bool paced = stats.TargetFps > 0 && float.IsFinite(stats.TargetFps);

        SourceFpsText.Text = stats.SourceFps > 0 ? $"{stats.SourceFps:0.0}" : NoValue;
        DisplayFpsText.Text = stats.DisplayFps <= 0 ? NoValue
            : paced ? $"{stats.DisplayFps:0.0} / {stats.TargetFps:0}" : $"{stats.DisplayFps:0.0}";
        FrameTimeText.Text = stats.FrameTimeMs > 0 ? $"{stats.FrameTimeMs:0.00} ms" : NoValue;
        LatencyText.Text = stats.LatencyMs > 0 ? $"{stats.LatencyMs:0.00} ms" : NoValue;
        BitrateText.Text = stats.BitrateMbps > 0 ? $"{stats.BitrateMbps:0.00} Mbps" : NoValue;
        BufferText.Text = stats.AudioStreamRate > 0 ? $"{stats.AudioQueueSize} frames" : NoValue;

        FrameTimeChart.SetValues(History(stats.FrameTimeHistory), stats.HistoryIndex);
        BitrateChart.SetValues(History(stats.BitrateHistory), stats.HistoryIndex);
        SourceFpsChart.SetValues(History(stats.SourceFpsHistory), stats.HistoryIndex);
        DisplayFpsChart.Guide = paced ? stats.TargetFps : double.NaN;
        DisplayFpsChart.SetValues(History(stats.DisplayFpsHistory), stats.HistoryIndex);
        LatencyChart.SetValues(History(stats.LatencyHistory), stats.HistoryIndex);
        AudioQueueChart.SetValues(History(stats.AudioQueueHistory), stats.HistoryIndex);

        VideoText.Text = stats.VideoWidth > 0 && stats.VideoHeight > 0
            ? $"{stats.VideoWidth} × {stats.VideoHeight}{AspectLabel(stats.VideoWidth, stats.VideoHeight)}"
            : NoValue;
        TransferredText.Text = stats.TotalBytes == 0 ? NoValue
            : stats.TotalBytes > 1073741824UL ? $"{stats.TotalBytes / 1073741824.0:0.00} GB"
            : $"{stats.TotalBytes / 1048576.0:0.0} MB";
        FramesText.Text = stats.TotalFrames == 0 ? NoValue
            : stats.DroppedFrames > 0 ? $"{stats.TotalFrames} | {stats.DroppedFrames} dropped"
            : $"{stats.TotalFrames} | stable";
        UptimeText.Text = stats.ConnectionSeconds > 0 ? Uptime((int)stats.ConnectionSeconds) : NoValue;
        ReceiverText.Text = stats.ServerState switch
        {
            Native.ServerRunning => "Advertised",
            Native.ServerStarting => "Starting",
            _ => "Offline",
        };

        string renderer = Marshal.PtrToStringAnsi((nint)stats.Renderer) ?? "";
        RendererText.Text = renderer.Length > 0 ? renderer : NoValue;
        TargetText.Text = paced ? $"{stats.TargetFps:0} fps" : NoValue;
        ZoomText.Text = $"{stats.Zoom:0.00}×";
        RotationText.Text = $"{stats.Rotation} deg";
        CleanFeedText.Text = stats.CleanFeedReady != 0 ? "Ready" : "Off";

        SampleRateText.Text = stats.AudioStreamRate <= 0 ? "No audio"
            : stats.AudioStreamRate == stats.AudioDeviceRate ? $"{stats.AudioStreamRate} Hz"
            : $"{stats.AudioStreamRate} Hz, resampled to {stats.AudioDeviceRate} Hz";
        SenderVolumeText.Text = $"{MainWindow.Percent(stats.SenderVolume)}%";
        InputLevelText.Text = stats.AudioStreamRate > 0 ? $"{MainWindow.Percent(stats.InputLevel)}%" : NoValue;
        UnderrunsText.Text = stats.AudioStreamRate > 0 ? $"{stats.AudioUnderruns}" : NoValue;
        AudioDroppedText.Text = stats.AudioStreamRate > 0 ? $"{stats.AudioDropped}" : NoValue;
    }

    private static unsafe float[] History(float* history)
    {
        return new ReadOnlySpan<float>(history, Native.HistorySize).ToArray();
    }

    private static string AspectLabel(int width, int height)
    {
        float ratio = (float)width / height;
        if (ratio > 1.76f && ratio < 1.78f) return " | 16:9";
        if (ratio > 1.59f && ratio < 1.61f) return " | 16:10";
        if (ratio > 1.32f && ratio < 1.34f) return " | 4:3";
        if (ratio > 2.32f && ratio < 2.35f) return " | 21:9";
        return "";
    }

    private static string Uptime(int totalSeconds)
    {
        int hours = totalSeconds / 3600;
        int minutes = totalSeconds % 3600 / 60;
        int seconds = totalSeconds % 60;
        if (hours > 0) return $"{hours}h {minutes:00}m {seconds:00}s";
        if (minutes > 0) return $"{minutes}m {seconds:00}s";
        return $"{seconds}s";
    }

    // Shortcuts also work while this window has the focus. Esc is left out: it
    // leaves fullscreen only when pressed in the main window.
    private void Window_KeyDown(object sender, KeyEventArgs e)
    {
        if (Owner is MainWindow main && e.Key != Key.Escape)
        {
            main.HandleKeyDown(e);
        }
    }
}
