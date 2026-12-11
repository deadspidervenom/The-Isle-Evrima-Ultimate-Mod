using Avalonia;
using System;
using System.Threading.Tasks;
using IsleCompanion.App.Services;

namespace IsleCompanion.App;

internal static class Program
{
    // Avalonia entry point. Do not touch any Avalonia types before
    // BuildAvaloniaApp() has run — same convention as the default template.
    //
    // [Crash-safety net] This app is a self-contained, console-less Release
    // build — an unhandled exception during startup gives NO visible error
    // dialog, it just silently ends the process (this bit us once already:
    // a malformed embedded window icon threw the instant MainWindow was
    // constructed, and the app simply vanished with nothing to explain why).
    // AppLogger.Init() + the two handlers below, plus the try/catch around
    // the actual run call, mean that class of bug now always leaves a
    // concrete "FATAL ..." line in logs\IsleCompanion.log even when there's
    // no window, no console, and no debugger attached to see it happen.
    [STAThread]
    public static void Main(string[] args)
    {
        AppLogger.Init();

        AppDomain.CurrentDomain.UnhandledException += (_, e) =>
            AppLogger.Fatal("AppDomain.UnhandledException (process is terminating)", e.ExceptionObject as Exception);

        TaskScheduler.UnobservedTaskException += (_, e) =>
        {
            AppLogger.Error("TaskScheduler.UnobservedTaskException", e.Exception);
            e.SetObserved(); // don't let an already-logged background fault also surface via finalization
        };

        try
        {
            BuildAvaloniaApp().StartWithClassicDesktopLifetime(args);
            AppLogger.Info("Exited normally.");
        }
        catch (Exception ex)
        {
            AppLogger.Fatal("Unhandled exception escaped StartWithClassicDesktopLifetime", ex);
            throw; // still let the OS/.NET host handle it normally after logging
        }
    }

    public static AppBuilder BuildAvaloniaApp() =>
        AppBuilder.Configure<App>()
            .UsePlatformDetect()
            .WithInterFont()
            .LogToTrace();
}
