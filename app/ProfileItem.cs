using System.ComponentModel;
using System.Runtime.CompilerServices;
using Windows.Networking.Vpn;

namespace OvpnApp;

/// <summary>A profile in the list: either stored in Windows or new and not yet saved.</summary>
public sealed class ProfileItem : INotifyPropertyChanged
{
    private string _name = "";
    private string _statusText = "";

    public string Name
    {
        get => _name;
        set { _name = value; OnChanged(); }
    }

    public string StatusText
    {
        get => _statusText;
        set { _statusText = value; OnChanged(); }
    }

    /// <summary>The Windows profile; null until saved (and briefly after a rename).</summary>
    public VpnPlugInProfile? Profile { get; set; }

    /// <summary>True once the profile exists in Windows under <see cref="SavedName"/>.</summary>
    public bool Persisted { get; set; }

    /// <summary>Shown when the stored configuration is missing or unreadable.</summary>
    public string? LoadWarning { get; set; }

    /// <summary>Snapshot: VpnPlugInProfile.ConnectionStatus reads the live state every time.</summary>
    public VpnManagementConnectionStatus Status { get; set; } = VpnManagementConnectionStatus.Disconnected;

    // The stored values, for change detection. Loaded when the profile is first selected.
    public bool Loaded { get; set; }
    public string SavedName { get; set; } = "";
    public string SavedText { get; set; } = "";
    public bool SavedSplit { get; set; } = true;
    /// <summary>"Use server default": routing follows the server's redirect-gateway.</summary>
    public bool SavedServerRouting { get; set; }

    // Unsaved editor state, kept when switching between profiles.
    public string? DraftText { get; set; }
    public bool? DraftSplit { get; set; }
    public bool? DraftServerRouting { get; set; }
    public string? DraftName { get; set; }

    public bool IsNew => !Persisted;
    public bool IsConnected => Status is VpnManagementConnectionStatus.Connected or VpnManagementConnectionStatus.Connecting;

    public event PropertyChangedEventHandler? PropertyChanged;
    private void OnChanged([CallerMemberName] string? p = null) => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(p));
}
