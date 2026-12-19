using System;
using System.Collections.ObjectModel;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using OvpnApp.Services;
using Windows.Networking.Vpn;
using Windows.Storage.Pickers;

namespace OvpnApp;

public sealed partial class MainWindow : Window
{
    private readonly ObservableCollection<ProfileItem> _items = new();
    private readonly VpnAgent _agent = new();
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(2) };
    private ProfileItem? _current;
    private bool _loadingEditor;
    private bool _busy;
    private bool _refreshing;

    public MainWindow()
    {
        InitializeComponent();
        ProfileList.ItemsSource = _items;
        AppWindow.Resize(new Windows.Graphics.SizeInt32(1100, 760));
        _timer.Tick += async (_, _) => await RefreshAsync();
        _timer.Start();
        _ = RefreshAsync();
    }

    // ------------------------------------------------------------------ list

    private async Task RefreshAsync()
    {
        if (_refreshing)
            return;
        _refreshing = true;
        try
        {
            var profiles = await _agent.GetProfilesAsync();
            foreach (var p in profiles)
            {
                var item = _items.FirstOrDefault(i => i.Persisted && string.Equals(i.SavedName, p.ProfileName, StringComparison.OrdinalIgnoreCase));
                if (item is null)
                {
                    item = new ProfileItem { Name = p.ProfileName, SavedName = p.ProfileName, Persisted = true };
                    _items.Add(item);
                }
                item.Profile = p;
                item.Status = p.ConnectionStatus; // snapshot: the property is live
                item.StatusText = StatusLabel(item.Status);
            }
            // Profiles removed elsewhere (Settings, PowerShell).
            foreach (var gone in _items.Where(i => i.Persisted && !profiles.Any(p =>
                         string.Equals(p.ProfileName, i.SavedName, StringComparison.OrdinalIgnoreCase))).ToList())
            {
                _items.Remove(gone);
                if (_current == gone)
                {
                    _current = null;
                    ShowCurrent();
                }
            }
            if (_current is null && ProfileList.SelectedItem is null)
                EmptyText.Visibility = _items.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
            UpdateButtons();
        }
        catch (Exception e)
        {
            CrashLog.Write("Refresh", e);
        }
        finally
        {
            _refreshing = false;
        }
    }

    private static string StatusLabel(VpnManagementConnectionStatus s) => s switch
    {
        VpnManagementConnectionStatus.Connected => "Connected",
        VpnManagementConnectionStatus.Connecting => "Connecting…",
        VpnManagementConnectionStatus.Disconnecting => "Disconnecting…",
        _ => "Disconnected",
    };

    private void ProfileList_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        StashDraft();
        _current = ProfileList.SelectedItem as ProfileItem;
        ShowCurrent();
    }

    // ------------------------------------------------------------------ editor

    // WinUI's TextBox turns "\n" into "\r"; compare and store with "\n".
    private static string Normalize(string s) => s.Replace("\r\n", "\n").Replace('\r', '\n');

    private string EditorText => Normalize(ConfigBox.Text);

    private void StashDraft()
    {
        if (_current is null || DetailPane.Visibility != Visibility.Visible)
            return;
        _current.DraftName = NameBox.Text;
        _current.DraftText = EditorText;
        _current.DraftSplit = SplitToggle.IsOn;
        _current.DraftServerRouting = ServerRoutingToggle.IsOn;
    }

    private void ShowCurrent()
    {
        Info.IsOpen = false;
        if (_current is null)
        {
            DetailPane.Visibility = Visibility.Collapsed;
            EmptyText.Text = _items.Count == 0 ? "Add a profile from an .ovpn file to get started." : "Select a profile.";
            EmptyText.Visibility = Visibility.Visible;
            return;
        }
        if (!_current.Loaded)
            LoadStored(_current);

        _loadingEditor = true;
        NameBox.Text = _current.DraftName ?? _current.SavedName;
        ConfigBox.Text = _current.DraftText ?? _current.SavedText;
        SplitToggle.IsOn = _current.DraftSplit ?? _current.SavedSplit;
        ServerRoutingToggle.IsOn = _current.DraftServerRouting ?? _current.SavedServerRouting;
        SplitToggle.IsEnabled = !ServerRoutingToggle.IsOn;
        _loadingEditor = false;

        EmptyText.Visibility = Visibility.Collapsed;
        DetailPane.Visibility = Visibility.Visible;
        if (_current.LoadWarning is not null)
            ShowInfo(InfoBarSeverity.Warning, _current.LoadWarning);
        Validate();
        UpdateButtons();
    }

    private static void LoadStored(ProfileItem item)
    {
        item.Loaded = true;
        try
        {
            var stored = ProfileStore.Get(item.SavedName);
            if (stored is null)
            {
                item.LoadWarning = "This profile could not be read from Windows.";
                return;
            }
            item.SavedSplit = stored.SplitTunneling;
            // Tolerates the <ConnectionDetails> element the platform injects (FINDINGS).
            var (state, text, serverRouting) = Native.Extract(stored.CustomConfiguration);
            item.SavedServerRouting = serverRouting;
            // With server routing Windows always stores split tunneling on; that isn't a choice
            // the user made, so the manual setting starts at full tunnel if they switch to it.
            if (serverRouting)
                item.SavedSplit = false;
            switch (state)
            {
                case Native.ExtractState.Ok:
                    item.SavedText = Normalize(text);
                    break;
                case Native.ExtractState.Missing:
                    item.LoadWarning = "This profile has no OpenVPN configuration yet (it was probably created in Settings). " +
                                       "Use “Replace from file…” or paste the contents of an .ovpn file, then select Save.";
                    break;
                default:
                    item.LoadWarning = $"The stored configuration can't be read ({text}). Import the .ovpn file again.";
                    break;
            }
        }
        catch (Exception e)
        {
            CrashLog.Write("LoadStored", e);
            item.LoadWarning = "This profile could not be read from Windows: " + e.Message;
        }
    }

    private Native.ProfileCheck? Validate()
    {
        var text = EditorText;
        if (string.IsNullOrWhiteSpace(text))
        {
            SummaryText.Text = "No configuration yet.";
            return null;
        }
        var c = Native.Check(text);
        SummaryText.Text = c.Ok
            ? $"Server {c.RemoteHost}:{c.RemotePort} ({c.Proto.ToUpperInvariant()}) · Sign-in: " +
              (c.NeedsCredentials ? "certificate, username and password" : "certificate")
            : $"Configuration problem: {c.Error}";
        return c;
    }

    private bool IsDirty() =>
        _current is not null &&
        (_current.IsNew ||
         NameBox.Text.Trim() != _current.SavedName ||
         EditorText != _current.SavedText ||
         ServerRoutingToggle.IsOn != _current.SavedServerRouting ||
         (!ServerRoutingToggle.IsOn && SplitToggle.IsOn != _current.SavedSplit));

    private void ServerRouting_Toggled(object sender, RoutedEventArgs e)
    {
        SplitToggle.IsEnabled = !ServerRoutingToggle.IsOn;
        Editor_Changed(sender, e);
    }

    // TextChanged arrives asynchronously after programmatic changes, so this only recomputes
    // state from current values (WireGuard report: async TextChanged made profiles look dirty).
    private void Editor_Changed(object sender, RoutedEventArgs e)
    {
        if (_loadingEditor || _current is null)
            return;
        Validate();
        UpdateButtons();
    }

    private void UpdateButtons()
    {
        AddButton.IsEnabled = !_busy;
        if (_current is null)
            return;
        SaveButton.IsEnabled = !_busy && IsDirty();
        DeleteButton.IsEnabled = !_busy;
        ImportButton.IsEnabled = !_busy;
        // Disconnect is never blocked by unsaved edits (WireGuard report).
        ConnectButton.Content = _current.IsConnected ? "Disconnect" : "Connect";
        ConnectButton.IsEnabled = !_busy && _current.Profile is not null &&
                                  _current.Status != VpnManagementConnectionStatus.Disconnecting;
        ConnectionText.Text = _current.IsNew ? "Not saved yet" : StatusLabel(_current.Status);
    }

    private void SetBusy(bool busy)
    {
        _busy = busy;
        UpdateButtons();
    }

    private void ShowInfo(InfoBarSeverity severity, string message)
    {
        Info.Severity = severity;
        Info.Message = message;
        Info.IsOpen = true;
    }

    // ------------------------------------------------------------------ actions

    private async Task<string?> PickOvpnFileAsync()
    {
        var picker = new FileOpenPicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(this));
        picker.FileTypeFilter.Add(".ovpn");
        picker.FileTypeFilter.Add(".conf");
        picker.FileTypeFilter.Add("*");
        var file = await picker.PickSingleFileAsync();
        return file?.Path;
    }

    private async void Add_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            var path = await PickOvpnFileAsync();
            if (path is null)
                return;
            var text = Normalize(await File.ReadAllTextAsync(path));
            var check = Native.Check(text);
            var name = UniqueName(Path.GetFileNameWithoutExtension(path));
            var item = new ProfileItem
            {
                Name = name,
                StatusText = "Not saved",
                Loaded = true,
                SavedSplit = false,
                DraftName = name,
                DraftText = text,
                // New profiles follow the server; if the user sets routing manually, the
                // default is full tunnel, so nothing leaks unless they choose split.
                DraftServerRouting = true,
                DraftSplit = false,
            };
            _items.Add(item);
            ProfileList.SelectedItem = item;
            ShowInfo(check.Ok ? InfoBarSeverity.Informational : InfoBarSeverity.Error,
                check.Ok ? "Review the profile, then select Save to add it to Windows." : "This file is not a valid OpenVPN profile: " + check.Error);
        }
        catch (Exception ex)
        {
            CrashLog.Write("Add", ex);
            ShowInfo(InfoBarSeverity.Error, "Could not read the file: " + ex.Message);
        }
    }

    private async void Import_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            var path = await PickOvpnFileAsync();
            if (path is null)
                return;
            ConfigBox.Text = Normalize(await File.ReadAllTextAsync(path));
            Validate();
            UpdateButtons();
            ShowInfo(InfoBarSeverity.Informational, "Configuration replaced. Select Save to store it.");
        }
        catch (Exception ex)
        {
            CrashLog.Write("Import", ex);
            ShowInfo(InfoBarSeverity.Error, "Could not read the file: " + ex.Message);
        }
    }

    private string UniqueName(string baseName)
    {
        baseName = string.IsNullOrWhiteSpace(baseName) ? "OpenVPN" : baseName.Trim();
        var name = baseName;
        for (int n = 2; _items.Any(i => string.Equals(i.Name, name, StringComparison.OrdinalIgnoreCase)); n++)
            name = $"{baseName} ({n})";
        return name;
    }

    private async void Save_Click(object sender, RoutedEventArgs e) => await SaveAsync();

    private async Task<bool> SaveAsync()
    {
        var item = _current;
        if (item is null)
            return false;
        var name = NameBox.Text.Trim();
        var text = EditorText;
        var serverRouting = ServerRoutingToggle.IsOn;
        var manualSplit = SplitToggle.IsOn;
        // Server routing needs Windows' split tunneling on: the plug-in then adds the routes for
        // a pushed redirect-gateway itself. With force tunnel Windows would route everything.
        var split = serverRouting || manualSplit;

        if (name.Length == 0)
        {
            ShowInfo(InfoBarSeverity.Error, "Enter a name for the profile.");
            return false;
        }
        if (_items.Any(i => i != item && string.Equals(i.Name, name, StringComparison.OrdinalIgnoreCase)))
        {
            ShowInfo(InfoBarSeverity.Error, "Another profile already has that name.");
            return false;
        }
        var check = Validate();
        if (check is null || !check.Ok)
        {
            ShowInfo(InfoBarSeverity.Error, check is null ? "Add an OpenVPN configuration before saving." : "The configuration has a problem: " + check.Error);
            return false;
        }
        bool renaming = item.Persisted && !string.Equals(name, item.SavedName, StringComparison.Ordinal);
        if (renaming && item.IsConnected)
        {
            ShowInfo(InfoBarSeverity.Error, "Disconnect before renaming this profile.");
            return false;
        }

        SetBusy(true);
        try
        {
            var xml = Native.Wrap(text, serverRouting);
            var server = check.RemoteHost; // a bare host: a URI breaks the plug-in (WireGuard report)
            var pfn = VpnAgent.PackageFamilyName;
            var oldName = item.SavedName;
            bool wasNew = item.IsNew;
            await Task.Run(() =>
            {
                if (wasNew)
                    ProfileStore.Create(name, server, xml, split, pfn);
                else if (renaming)
                {
                    // Rename = create the new profile, then delete the old one.
                    ProfileStore.Create(name, server, xml, split, pfn);
                    ProfileStore.Remove(oldName);
                }
                else
                    ProfileStore.Update(name, server, xml, split);
            });
            if (renaming)
                item.Profile = null; // rebound to the new profile by the next refresh
            item.Persisted = true;
            item.SavedName = name;
            item.SavedText = text;
            item.SavedSplit = manualSplit;
            item.SavedServerRouting = serverRouting;
            item.Name = name;
            item.LoadWarning = null;
            item.DraftName = null;
            item.DraftText = null;
            item.DraftSplit = null;
            item.DraftServerRouting = null;
            ShowInfo(InfoBarSeverity.Success, "Saved.");
        }
        catch (Exception ex)
        {
            CrashLog.Write("Save", ex);
            ShowInfo(InfoBarSeverity.Error, "Could not save the profile: " + ex.Message);
            return false;
        }
        finally
        {
            SetBusy(false);
        }
        await RefreshAsync();
        UpdateButtons();
        return true;
    }

    private async void Connect_Click(object sender, RoutedEventArgs e)
    {
        var item = _current;
        if (item?.Profile is null)
            return;
        if (item.IsConnected)
        {
            SetBusy(true);
            try
            {
                await _agent.DisconnectAsync(item.Profile);
            }
            catch (Exception ex)
            {
                CrashLog.Write("Disconnect", ex);
                ShowInfo(InfoBarSeverity.Error, "Could not disconnect: " + ex.Message);
            }
            finally
            {
                SetBusy(false);
            }
            await RefreshAsync();
            return;
        }
        if (IsDirty())
        {
            ShowInfo(InfoBarSeverity.Warning, "Save your changes before connecting.");
            return;
        }

        SetBusy(true);
        ConnectionText.Text = "Connecting…";
        Info.IsOpen = false;
        var started = DateTime.Now.AddSeconds(-1);
        try
        {
            var result = await _agent.ConnectAsync(item.Profile);
            var last = LastConnect.Read();
            bool fresh = last is not null && last.When >= started;
            if (result == VpnManagementErrorStatus.Ok)
            {
                if (fresh && last!.Notes.Length > 0)
                    ShowInfo(InfoBarSeverity.Warning, string.Join(Environment.NewLine, last.Notes));
            }
            else
                ShowInfo(InfoBarSeverity.Error, fresh && !last!.Ok ? last.Message : $"The connection failed ({result}).");
        }
        catch (Exception ex)
        {
            CrashLog.Write("Connect", ex);
            ShowInfo(InfoBarSeverity.Error, "Could not connect: " + ex.Message);
        }
        finally
        {
            SetBusy(false);
        }
        await RefreshAsync();
    }

    private async void Delete_Click(object sender, RoutedEventArgs e)
    {
        var item = _current;
        if (item is null)
            return;
        var dialog = new ContentDialog
        {
            Title = $"Delete “{item.Name}”?",
            Content = item.IsNew ? "The unsaved profile is discarded." : "The VPN profile is removed from Windows.",
            PrimaryButtonText = "Delete",
            CloseButtonText = "Cancel",
            DefaultButton = ContentDialogButton.Close,
            XamlRoot = Content.XamlRoot,
        };
        if (await dialog.ShowAsync() != ContentDialogResult.Primary)
            return;

        SetBusy(true);
        try
        {
            if (item.Persisted)
            {
                if (item.IsConnected && item.Profile is not null)
                    await _agent.DisconnectAsync(item.Profile);
                var name = item.SavedName;
                await Task.Run(() => ProfileStore.Remove(name));
            }
            _current = null;
            _items.Remove(item);
        }
        catch (Exception ex)
        {
            CrashLog.Write("Delete", ex);
            ShowInfo(InfoBarSeverity.Error, "Could not delete the profile: " + ex.Message);
        }
        finally
        {
            SetBusy(false);
        }
        ShowCurrent();
        await RefreshAsync();
    }
}
