# VPN Plugin for OpenVPN

Connect to OpenVPN servers from Windows' built-in VPN client.

This is my first "vibe-coded" program. Thankfully, it is not doing the actual VPN implementation. It is just gluing the official OpenVPN software to Windows. :)

This package adds OpenVPN as a VPN provider in Windows. You add your `.ovpn` profile once. After that, the connection works like any other Windows VPN: it shows in **Settings → Network & internet → VPN** and in the network flyout on the taskbar. You can also connect with `rasdial`. It does not install a TAP or Wintun driver or a background service. The OpenVPN protocol runs in the [openvpn3](https://github.com/OpenVPN/openvpn3) client library, inside the Windows VPN platform's sandbox.

## What works

- UDP and TCP transports.
- Client certificate sign-in, with the certificate and key inline in the profile (`<cert>`, `<key>`, `<ca>`, `<tls-crypt>`, `<tls-auth>` blocks).
- Username and password sign-in (`auth-user-pass`). The plug-in can also use it without a client certificate, if the server allows that.
- Split tunnel or full tunnel, chosen per profile.
- DNS pushed by the server (`dhcp-option DNS` / `DOMAIN`).
- Reconnects after the server restarts.

Not supported: `pkcs12`, `cryptoapicert` (certificates in the Windows certificate store) and external private keys. Profiles must contain everything inline. Paths to files on disk do not work, because the plug-in can't read your files.

## Requirements

- Windows 11, x64 or ARM64. ARM64 builds are produced but have not been tested on ARM64 hardware yet.
- Administrator rights, once, to trust the signing certificate (see below).

## Installation

There are no Microsoft Store or signed public releases yet. You install a `.msix` package together with the certificate it was signed with.

### 1. Get the package

Either:

- ask the person who distributes it to you for the signed `.msix` and the matching `.cer` certificate, or
- [build it yourself](#building-from-source).

Builds from this repository's GitHub Actions are signed only when the repository has a signing certificate configured. An **unsigned** package can't be installed by double-clicking it.

### 2. Trust the signing certificate (once per machine)

Skip this if the package is signed with a certificate your PC already trusts.

In an **elevated** PowerShell window:

```powershell
Import-Certificate -FilePath .\OvpnPluginDev.cer -CertStoreLocation Cert:\LocalMachine\TrustedPeople
```

### 3. Install

Double-click the `.msix` file and select **Install**, or in PowerShell:

```powershell
Add-AppxPackage .\VpnPluginForOpenVpn_0.1.0.0_x64.msix
```

The Start menu now has **VPN Plugin for OpenVPN**.

## Usage

### Add a profile

1. Open **VPN Plugin for OpenVPN** from the Start menu.
2. Select **Add from .ovpn file…** and choose your profile.
3. Review the profile:
   - **Name**: how the connection appears in Windows. The file name is used by default.
   - **Use server default** (on for new profiles): the server decides. If it pushes `redirect-gateway`, all traffic goes through the VPN; otherwise only the networks it pushes do.
   - **Split tunneling** (used only when **Use server default** is off; full tunnel by default):
     - **On** ("Only the server's routes"): only traffic for the networks the server pushes goes through the VPN. Everything else uses your normal connection.
     - **Off** ("All traffic through the VPN"): all traffic goes through the VPN.
   - **OpenVPN configuration**: the profile text. You can edit it here.
4. Select **Save**. The app checks the configuration first and explains any problem.

The profile is now a Windows VPN connection.

### Connect and disconnect

Use any of these:

- the **Connect** / **Disconnect** button in the app;
- the network icon on the taskbar → **VPN**;
- **Settings → Network & internet → VPN**;
- the command line: `rasdial "<profile name>"` and `rasdial "<profile name>" /disconnect`.

If the profile uses `auth-user-pass`, Windows shows a sign-in prompt when you connect. To skip the prompt next time, open **Settings → Network & internet → VPN**, select the profile, then **Advanced options → Edit**, and tick **Remember my sign-in info**. From the command line you can pass the credentials directly: `rasdial "<profile name>" <username> <password>`.

### Change or remove a profile

Select the profile in the app. You can:

- edit the name, split tunneling or configuration, then select **Save**;
- select **Replace from file…** to load an updated `.ovpn`;
- select **Delete** to remove the connection from Windows.

Disconnect before you rename a profile.

> Profiles created directly in Windows Settings (**Add VPN** → provider "VPN Plugin for OpenVPN") have no OpenVPN configuration, and connecting fails with a message saying so. Open the profile in the app and paste or import the configuration.

## How routing and DNS behave

- With **Use server default** on, the server decides: a pushed `redirect-gateway` sends all traffic through the VPN (the plug-in adds `0.0.0.0/1` + `128.0.0.0/1`, and `::/1` + `8000::/1` for IPv6, with the server itself kept outside). Without `redirect-gateway`, it works like split tunneling below. Windows Settings shows these profiles as split tunnel; that is expected.
- With **Use server default** off, **the split-tunneling switch decides routing**, not the server. If the server pushes `redirect-gateway` while split tunneling is on, the plug-in ignores it and the app shows a note after you connect.
- With split tunneling **on**, only these networks go through the VPN:
  - routes the server pushes (`route`, `route-ipv6`);
  - `route` / `route-ipv6` lines in your own profile. Add these if the server only pushes `redirect-gateway` but you want split tunneling. For example, `route 10.0.0.0 255.0.0.0`.

  A `route … net_gateway` line excludes that network from the VPN.
- If the server gives you no IPv6 address, the plug-in blocks IPv6 traffic in full-tunnel mode (and when the server's `redirect-gateway` applies), so IPv6 can't bypass the VPN. Sites with both IPv4 and IPv6 addresses then use IPv4.
- **DNS follows the server**, like the official OpenVPN client does:
  - If the server pushes `redirect-gateway`, its DNS servers answer all names.
  - Otherwise they answer only names in the pushed `DOMAIN`s.
- Don't use `nslookup` to test VPN DNS. It bypasses the Windows rules that send names to the VPN's DNS servers. Use `Resolve-DnsName`, `ping` or a browser instead.

## Troubleshooting

When a connection fails, the app shows the reason. For more detail, look at the plug-in's log in the package's local folder:

```powershell
$pfn = (Get-AppxPackage OvpnPlugin.Dev).PackageFamilyName
notepad "$env:LOCALAPPDATA\Packages\$pfn\LocalState\plugin.log"
```

The same folder holds `app-errors.log` for errors in the app itself. Passwords are never written to the logs.

Common messages:

| Message | Cause |
|---|---|
| "This VPN profile has no OpenVPN configuration yet…" | The profile was created in Windows Settings. Add the configuration in the app. |
| "The server rejected the username or password." | Wrong credentials. If they were saved, clear **Remember my sign-in info** and connect again. |
| "The username and password prompt timed out…" | Windows stops waiting for the prompt after 5 minutes. Close the prompt and connect again. |
| "…aren't supported. Use inline `<cert>` and `<key>` blocks." | The profile uses `pkcs12`, `cryptoapicert` or an external key. Export the certificate and key and paste them inline. |
| "Timed out connecting to the server." | The server is unreachable on the `remote` host, port and protocol. |

## Uninstalling

1. Delete your profiles in the app, or in **Settings → Network & internet → VPN**.
2. Uninstall **VPN Plugin for OpenVPN** from **Settings → Apps → Installed apps**.

Uninstalling also removes the logs. To remove the certificate too, delete it from **Local Machine → Trusted People** in `certlm.msc`.

---

## Building from source

### Prerequisites

- **Visual Studio 2026** (18.x) with these components:
  - **Desktop development with C++**;
  - **vcpkg**;
  - for ARM64 builds, **MSVC ARM64 build tools**.
- **.NET 10 SDK**.
- The source, including the **openvpn3** submodule (`external/openvpn3`, pinned to the commit this repository records):

  ```powershell
  git clone --recursive https://github.com/agoeckner/windows-openvpn-provider.git
  ```

  In an existing clone, or after pulling a change that moves the submodule, run `git submodule update --init`.

The first build compiles OpenSSL and the other vcpkg dependencies. It takes several minutes.

### Build a signed MSIX

```powershell
cd windows-openvpn-provider

# Once: create a test signing certificate (CN=OvpnPluginDev, matching the package manifest).
# -Trust also trusts it on this machine; run that from an elevated prompt.
tools\New-DevCertificate.ps1 -Password (Read-Host -AsSecureString 'PFX password') -Trust

# Build and sign. Output: out\msix\x64\...\*.msix
tools\Build-Msix.ps1 -CertPath out\cert\OvpnPluginDev.pfx -CertPassword (Read-Host -AsSecureString 'PFX password')

# ARM64, or an unsigned package:
tools\Build-Msix.ps1 -Platform ARM64 -CertPath out\cert\OvpnPluginDev.pfx
tools\Build-Msix.ps1 -NoSign
```

The certificate's subject must equal the `Publisher` in [app/Package.appxmanifest](app/Package.appxmanifest). To give the package and `OvpnPluginDev.cer` to someone else, have them follow [Installation](#installation). Keep the `.pfx` file private.

### Development registration

With **Developer Mode** turned on, you can skip packaging and signing. This script builds the app and registers the build output in place. It can also create a profile from an `.ovpn` file:

```powershell
tools\Register-Dev.ps1 -OvpnFile C:\path\client.ovpn -ProfileName MyVpn            # split tunnel
tools\Register-Dev.ps1 -OvpnFile C:\path\client.ovpn -ProfileName MyVpn -ForceTunnel
tools\Register-Dev.ps1 -OvpnFile C:\path\client.ovpn -ProfileName MyVpn -ServerRouting # use server default
```

The development registration and the signed package have the same identity. Remove one before installing the other.

### Tests

```powershell
cmd /c "tools\vsdev.cmd cmake --preset x64"
cmd /c "tools\vsdev.cmd cmake --build --preset x64"
out\build\x64\unit_tests.exe
```

[tools/uia/Test-App.ps1](tools/uia/Test-App.ps1) drives the management app through UI Automation. Design notes and platform findings are in [docs/FINDINGS.md](docs/FINDINGS.md).
