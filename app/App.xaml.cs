using System.Threading.Tasks;
using Microsoft.UI.Xaml;
using OvpnApp.Services;

namespace OvpnApp;

public partial class App : Application
{
    private Window? _window;

    public App()
    {
        InitializeComponent();
        UnhandledException += (_, e) => CrashLog.Write("UnhandledException", e.Exception);
        System.AppDomain.CurrentDomain.UnhandledException += (_, e) => CrashLog.Write($"AppDomain.UnhandledException: {e.ExceptionObject}");
        TaskScheduler.UnobservedTaskException += (_, e) =>
        {
            CrashLog.Write("UnobservedTaskException", e.Exception);
            e.SetObserved();
        };
    }

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        _window = new MainWindow();
        _window.Activate();
    }
}
