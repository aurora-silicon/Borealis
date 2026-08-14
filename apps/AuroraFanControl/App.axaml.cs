using System;
using System.Linq;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.ApplicationLifetimes;
using Avalonia.Markup.Xaml;
using AuroraFanControl.ViewModels;
using AuroraFanControl.Views;

namespace AuroraFanControl;

public partial class App : Application
{
    public override void Initialize() => AvaloniaXamlLoader.Load(this);

    public override void OnFrameworkInitializationCompleted()
    {
        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime desktop)
        {
            var vm = new MainViewModel();
            var window = new MainWindow { DataContext = vm };
            window.Opened += (_, _) =>
            {
                MoveToSecondaryScreen(window);
                vm.Start();
            };
            window.Closing += (_, _) => vm.Stop();
            desktop.MainWindow = window;
        }
        base.OnFrameworkInitializationCompleted();
    }

    // Dev screenshot workflow: with AURORA_OPEN_ON_SECONDARY=1, open centered on
    // the non-primary display (the built-in "S123" panel here) so captures land
    // there instead of the main monitor.
    private static void MoveToSecondaryScreen(Window window)
    {
        if (Environment.GetEnvironmentVariable("AURORA_OPEN_ON_SECONDARY") != "1")
            return;
        var screens = window.Screens;
        var target = screens?.All.FirstOrDefault(s => !s.IsPrimary);
        if (target is null)
            return;
        var b = target.Bounds; // physical pixels
        int w = (int)(window.Width * target.Scaling);
        int h = (int)(window.Height * target.Scaling);
        window.Position = new PixelPoint(
            b.X + Math.Max(0, (b.Width - w) / 2),
            b.Y + Math.Max(0, (b.Height - h) / 2));
    }
}
