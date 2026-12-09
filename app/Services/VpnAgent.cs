using System;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using Windows.ApplicationModel;
using Windows.Networking.Vpn;

namespace OvpnApp.Services;

/// <summary>
/// Lists this provider's profiles and connects/disconnects them through VpnManagementAgent.
/// The agent can go stale after a network change and throw E_HANDLE: recreate it and retry once.
/// </summary>
internal sealed class VpnAgent
{
    private const int E_HANDLE = unchecked((int)0x80070006);
    private VpnManagementAgent _agent = new();

    public static string PackageFamilyName => Package.Current.Id.FamilyName;

    private async Task<T> WithAgent<T>(Func<VpnManagementAgent, Task<T>> op)
    {
        try
        {
            return await op(_agent);
        }
        catch (COMException e) when (e.HResult == E_HANDLE)
        {
            CrashLog.Write("VpnManagementAgent went stale (E_HANDLE); recreating it");
            _agent = new VpnManagementAgent();
            return await op(_agent);
        }
    }

    public Task<List<VpnPlugInProfile>> GetProfilesAsync() => WithAgent(async a =>
    {
        var all = await a.GetProfilesAsync();
        return all.OfType<VpnPlugInProfile>()
            .Where(p => string.Equals(p.VpnPluginPackageFamilyName, PackageFamilyName, StringComparison.OrdinalIgnoreCase))
            .OrderBy(p => p.ProfileName, StringComparer.CurrentCultureIgnoreCase)
            .ToList();
    });

    public Task<VpnManagementErrorStatus> ConnectAsync(VpnPlugInProfile p) => WithAgent(async a => await a.ConnectProfileAsync(p));

    public Task<VpnManagementErrorStatus> DisconnectAsync(VpnPlugInProfile p) => WithAgent(async a => await a.DisconnectProfileAsync(p));
}
