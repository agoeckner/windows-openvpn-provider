using System;
using System.IO;
using Windows.Storage;

namespace OvpnApp.Services;

/// <summary>Appends diagnostics to LocalState\app-errors.log.</summary>
internal static class CrashLog
{
    private static readonly object Gate = new();

    public static void Write(string message)
    {
        try
        {
            var path = Path.Combine(ApplicationData.Current.LocalFolder.Path, "app-errors.log");
            lock (Gate)
                File.AppendAllText(path, $"{DateTime.Now:yyyy-MM-dd HH:mm:ss.fff} {message}{Environment.NewLine}");
        }
        catch
        {
            // logging must never throw
        }
    }

    public static void Write(string where, Exception e) => Write($"{where}: {e}");
}
