using System;
using System.Linq;
using Microsoft.Management.Infrastructure;

namespace OvpnApp.Services;

/// <summary>
/// Creates, updates, reads and removes per-user VPN profiles through the WMI class behind the
/// VpnClient PowerShell cmdlets. VpnManagementAgent can only store the server as a URI (which
/// breaks the plug-in's ServerHostNameList) and can't set split tunneling (WireGuard report).
/// </summary>
internal static class ProfileStore
{
    private const string Namespace = "root/Microsoft/Windows/RemoteAccess/Client";
    private const string Class = "PS_VpnConnection";

    public sealed record StoredProfile(string Name, string ServerAddress, string CustomConfiguration, bool SplitTunneling);

    private static CimMethodResult Invoke(string method, params (string Name, object Value, CimType Type)[] args)
    {
        using var session = CimSession.Create(null);
        var p = new CimMethodParametersCollection();
        foreach (var (name, value, type) in args)
            p.Add(CimMethodParameter.Create(name, value, type, CimFlags.In));
        var result = session.InvokeMethod(Namespace, Class, method, p);
        if (result.ReturnValue?.Value is uint rc && rc != 0)
            throw new InvalidOperationException($"{method} failed with code {rc}.");
        return result;
    }

    public static void Create(string name, string server, string customConfiguration, bool splitTunneling, string packageFamilyName)
    {
        Invoke("NewByThirdParty",
            ("Name", name, CimType.String),
            ("ServerAddress", server, CimType.String),
            ("PlugInApplicationID", packageFamilyName, CimType.String),
            ("CustomConfiguration", customConfiguration, CimType.String),
            ("SplitTunneling", splitTunneling, CimType.Boolean),
            ("RememberCredential", false, CimType.Boolean),
            ("Force", true, CimType.Boolean));
    }

    public static void Update(string name, string server, string customConfiguration, bool splitTunneling)
    {
        Invoke("SetByThirdParty",
            ("Name", name, CimType.String),
            ("ServerAddress", server, CimType.String),
            ("CustomConfiguration", customConfiguration, CimType.String),
            ("SplitTunneling", splitTunneling, CimType.Boolean),
            ("ThirdPartyVpn", true, CimType.Boolean),
            ("Force", true, CimType.Boolean));
    }

    public static void Remove(string name)
    {
        Invoke("Remove",
            ("Name", new[] { name }, CimType.StringArray),
            ("Force", true, CimType.Boolean));
    }

    public static StoredProfile? Get(string name)
    {
        var result = Invoke("Get", ("Name", new[] { name }, CimType.StringArray));
        if (result.OutParameters["cmdletOutput"]?.Value is not CimInstance[] items || items.Length == 0)
            return null;
        var i = items[0];
        string S(string p) => i.CimInstanceProperties[p]?.Value?.ToString() ?? "";
        bool B(string p) => i.CimInstanceProperties[p]?.Value is bool b && b;
        return new StoredProfile(S("Name"), S("ServerAddress"), S("CustomConfiguration"), B("SplitTunneling"));
    }
}
