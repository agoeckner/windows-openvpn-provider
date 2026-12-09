using System;
using System.IO;
using System.Linq;
using Windows.Storage;

namespace OvpnApp.Services;

/// <summary>
/// Reads LocalFolder\last-connect.txt, written by the plug-in after each Connect: the app can't
/// read the message the plug-in passes to VpnChannel.SetErrorMessage.
/// </summary>
internal static class LastConnect
{
    public sealed record Result(bool Ok, string Message, string[] Notes, DateTime When);

    public static Result? Read()
    {
        try
        {
            var path = Path.Combine(ApplicationData.Current.LocalFolder.Path, "last-connect.txt");
            if (!File.Exists(path))
                return null;
            var lines = File.ReadAllLines(path);
            if (lines.Length == 0)
                return null;
            bool ok = lines[0] == "ok";
            string message = !ok && lines.Length > 1 ? lines[1] : "";
            var notes = lines.Where(l => l.StartsWith("note: ")).Select(l => l["note: ".Length..]).ToArray();
            return new Result(ok, message, notes, File.GetLastWriteTime(path));
        }
        catch (Exception)
        {
            return null;
        }
    }
}
