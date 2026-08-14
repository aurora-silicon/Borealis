using System;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.Interactivity;
using Avalonia.Markup.Xaml;
using AuroraFanControl.Services;
using AuroraFanControl.ViewModels;

namespace AuroraFanControl.Views;

public partial class MainWindow : Window
{
    public MainWindow()
    {
        AvaloniaXamlLoader.Load(this);

        if (System.Environment.GetEnvironmentVariable("AURORA_SCROLL_DEBUG") == "1")
        {
            var t = new Avalonia.Threading.DispatcherTimer { Interval = System.TimeSpan.FromSeconds(3) };
            t.Tick += (_, _) =>
            {
                t.Stop();
                var sv = this.FindControl<ScrollViewer>("Scroller");
                var pg = this.FindControl<StackPanel>("ThermalsPage");
                System.Console.Error.WriteLine(
                    $"SCROLLDBG client={ClientSize.Height} " +
                    $"extent={sv?.Extent.Height} viewport={sv?.Viewport.Height} offset={sv?.Offset.Y} " +
                    $"pageDesired={pg?.DesiredSize.Height} pageBounds={pg?.Bounds.Height}");
            };
            t.Start();
        }
    }

    private MainViewModel? Vm => DataContext as MainViewModel;

    // The window has a unified (extended) title bar, so there is no OS drag
    // strip.  Empty regions of the nav rail and the top title-bar band call
    // BeginMoveDrag so the window can still be moved.  Bubbling means this only
    // fires when an inner control (a nav item, a slider, a button) did not
    // already handle the press.
    private void OnTitleDrag(object? sender, PointerPressedEventArgs e)
    {
        if (e.GetCurrentPoint(this).Properties.IsLeftButtonPressed)
            BeginMoveDrag(e);
    }

    // A global preset chip: apply to every fan.
    private void OnPresetClick(object? sender, RoutedEventArgs e)
    {
        if (sender is Button { Tag: FanPreset preset })
            Vm?.ApplyPresetToAll(preset);
    }

    // Releasing a fan's slider commits that fan to a fixed custom RPM.
    private void OnFanSliderReleased(object? sender, PointerReleasedEventArgs e)
    {
        if (sender is Slider { Tag: FanViewModel fan } slider)
            fan.SetCustom((float)slider.Value);
    }

    // Charge-limit "Apply": the ONLY path that writes the limit. Never fires on
    // start — the SET_CHARGE_LIMIT IOCTL runs strictly on this user click.
    private void OnApplyChargeLimit(object? sender, RoutedEventArgs e)
        => Vm?.Battery.ApplyChargeLimit();
}
