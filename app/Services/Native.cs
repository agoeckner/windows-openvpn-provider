using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace OvpnApp.Services;

/// <summary>
/// The plug-in DLL's C exports (src/plugin/exports.cpp): the app validates profiles and builds
/// the CustomConfiguration envelope with exactly the code the plug-in uses.
/// </summary>
internal static partial class Native
{
    private const string Dll = "ovpn_plugin.dll";
    private const int BufferChars = 1 << 20; // larger than openvpn3's maximum profile size

    [LibraryImport(Dll, EntryPoint = "ovpn_check_config", StringMarshalling = StringMarshalling.Utf16)]
    private static partial int CheckConfig(string profile, [Out] char[] output, int outputChars);

    [LibraryImport(Dll, EntryPoint = "ovpn_wrap_config", StringMarshalling = StringMarshalling.Utf16)]
    private static partial int WrapConfig(string profile, [Out] char[] output, int outputChars);

    [LibraryImport(Dll, EntryPoint = "ovpn_extract_config", StringMarshalling = StringMarshalling.Utf16)]
    private static partial int ExtractConfig(string xml, [Out] char[] output, int outputChars);

    private static string Text(char[] buffer)
    {
        int n = System.Array.IndexOf(buffer, '\0');
        return new string(buffer, 0, n < 0 ? buffer.Length : n);
    }

    public sealed record ProfileCheck(
        bool Ok, string Error, string RemoteHost, string RemotePort, string Proto,
        bool NeedsCredentials, string ProfileName, bool RedirectGateway);

    public static ProfileCheck Check(string profile)
    {
        var buffer = new char[64 * 1024];
        int rc = CheckConfig(profile, buffer, buffer.Length);
        if (rc < 0)
            return new ProfileCheck(false, "The profile could not be checked.", "", "", "", false, "", false);
        var v = new Dictionary<string, string>();
        foreach (var line in Text(buffer).Split('\n'))
        {
            int eq = line.IndexOf('=');
            if (eq > 0)
                v[line[..eq]] = line[(eq + 1)..];
        }
        string Get(string k) => v.TryGetValue(k, out var s) ? s : "";
        return new ProfileCheck(Get("ok") == "1", Get("error"), Get("remote_host"), Get("remote_port"), Get("proto"),
            Get("needs_credentials") == "1", Get("profile_name"), Get("redirect_gateway") == "1");
    }

    public static string Wrap(string profile)
    {
        var buffer = new char[BufferChars];
        int rc = WrapConfig(profile, buffer, buffer.Length);
        if (rc != 0)
            throw new System.InvalidOperationException("The profile is too large.");
        return Text(buffer);
    }

    public enum ExtractState { Ok, Missing, Invalid }

    public static (ExtractState State, string Text) Extract(string xml)
    {
        var buffer = new char[BufferChars];
        int rc = ExtractConfig(xml ?? "", buffer, buffer.Length);
        return rc switch
        {
            0 => (ExtractState.Ok, Text(buffer)),
            2 => (ExtractState.Missing, ""),
            1 => (ExtractState.Invalid, Text(buffer)),
            _ => (ExtractState.Invalid, "The stored configuration could not be read."),
        };
    }
}
