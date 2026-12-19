# Phase 0 findings: IVpnPlugIn platform spike

Measured on Windows 11 build 26300 (x64) with the spike, which has since been removed from the repo. Its code is in `spike/` at commit `d857698` (`git show d857698:spike/...`). The spike is an instrumented `IVpnPlugIn` that speaks a toy protocol to a throwaway test server, which is kept outside the repo. Each item below says what was tested and what was observed. "Verified" means it was exercised end to end on this machine.

Spike options are `key=value` lines in the profile's custom configuration (see `parse_options` in `spike/plugin/plugin.cpp`). `spike/Register-Spike.ps1` built the spike, registered it loose and recreated the test profile.

## Summary

| # | Question | Result |
|---|----------|--------|
| a | Provider is listed and `Connect` fires | **Verified.** Loose-registered package with a hidden app-container host and an in-proc task DLL. No UI app needed. |
| b | Pre-Start I/O on the associated socket | **Verified, UDP and TCP.** TCP handoff loses no bytes (3/3 runs). |
| c | Append/Flush from a worker thread | **Verified.** 1 ms RTT, same as the synchronous path. 18 µs/packet worker cost. |
| d | Idle suspension | The host is **throttled, not suspended**: timer gaps up to about 14 s when truly idle (1.5–4 s with some traffic). Opting out of power throttling doesn't help. `GetKeepAlivePayload` was never called. |
| e | `RequestCredentialsAsync` from the background host | **Verified.** Settings shows the system credential prompt, and the plug-in receives the username and password. With `rasdial name user pass` the credentials arrive with no prompt; with plain `rasdial name` none are returned. |
| f | How long `Connect` may block | **About 95 s**, after which the host process is **killed** and `Connect` is retried. |
| g | `/1` pair + exclusion routes under `SplitTunneling=true` | **Verified**, but **not adopted**: the profile's `SplitTunneling` flag is authoritative (see g). |
| h | openvpn3 builds and runs in the app container | **Verified (x64).** Static openvpn3 + OpenSSL 3.6.5 DLL, `eval_config` runs inside the host. ARM64 not built (no ARM64 MSVC libraries installed). |

## Details

### b. Pre-Start handshake on the associated socket

- **UDP:** register `DatagramSocket.MessageReceived`, then `AddAndAssociateTransport`, then `ConnectAsync`. After that, `OutputStream` writes and `MessageReceived` reads both work before `Start`. A hello/config exchange took about 40 ms.
- **TCP:** `StreamSocket` with `AddAndAssociateTransport` + `ConnectAsync`. `OutputStream` writes and exact-length `InputStream.ReadAsync` reads work before `Start`. The server sent 200 framed messages immediately after the config frame. All of them reached `Decapsulate` after `Start`, starting at sequence 0, in order, with no gaps, in 3 of 3 runs. The rule that makes this safe: **never leave a read outstanding when calling `Start`.** Read one complete frame at a time and stop once the configuration has arrived.
- `Decapsulate` hands TCP data over as **arbitrary chunks**: 207 frames arrived in 8 calls. Reassembly is required.
- **UDP handoff window:** when `MessageReceived` is left registered, it still receives a couple of datagrams around `Start` and then nothing more, because the platform owns the socket. Datagrams that arrive between the last pre-Start read and `Start` land either in the handler or in `Decapsulate`. **Keep the handler until `Start` returns and feed whatever it receives to the protocol engine.**
- **Pitfall: a TCP transport to the machine's own address fails `Start` with `0x8007273D` (WSAEOPNOTSUPP).** This happens with every association API (`AddAndAssociateTransport`, `AssociateTransport`) and every start API (`Start`, `StartWithMainTransport`, `StartExistingTransports`). It also happens with no pre-Start I/O at all. The same plug-in against a server in WSL (`172.19.x.x`) works. UDP to the machine's own address works. **TCP tests need a server that is not on the local host**, for example in a WSL distro rather than a Docker-Desktop port on the LAN IP.
- `Decapsulate` starts being called **during** `Start`, before it returns, and from **more than one thread**. For UDP, two threads were observed calling `Decapsulate` concurrently. Plug-in state touched by `Decapsulate` must be thread-safe. Posting to a single engine thread solves this.
- `Encapsulate` is also called before `Start` returns.

### c. Asynchronous output: `Append*PacketBuffer` + `Flush*` from a worker thread

- From a worker thread outside any callback: `GetVpnSendPacketBuffer` / `GetVpnReceivePacketBuffer` → fill → `AppendVpnSendPacketBuffer` / `AppendVpnReceivePacketBuffer` → `FlushVpnSendPacketBuffers` / `FlushVpnReceivePacketBuffers`. This gives a 1 ms ping RTT to the toy server, identical to the synchronous output-list path.
- **The platform's outgoing packet buffer must go back to it.** In async mode, after copying a packet out of the `packets` list in `Encapsulate`, **re-append the same buffer to `packets`**. This returns it to the pool; 50,143 packets were processed with no re-delivery. If the buffer is simply dropped, the pool runs dry after about 7,200 packets. `Encapsulate` is then never called again and the tunnel is dead.
- **Flush periodically.** Appending thousands of send buffers before one flush exhausts the send pool: `GetVpnSendPacketBuffer` throws `std::bad_alloc` (E_OUTOFMEMORY). Flushing every 64 appends, and flushing then retrying once on exhaustion, fixed it. A 50k-packet burst caused no retries.
- **Bound the queue.** A 50k × 1200-byte burst in 0.8 s overran an unbounded queue. With a 4096-job cap, about 2k packets were dropped and the tunnel stayed healthy (ping 1 ms immediately afterwards).
- Worker cost is **18 µs per packet**, mostly `GetVpnSendPacketBuffer` (the WireGuard report measured 16 µs). That is about 55k packets/s on one worker thread.
- A self-inflicted bug worth remembering: two threads waiting on one condition variable with `notify_one()` made the worker miss wake-ups. This looked like 0.3–4 s platform latency. Give each waiter its own condition variable.

### d. Idle behaviour

- A 1 s `wait_for` timer in the host ran with gaps of 1.5–4 s while the tunnel carried little traffic. That looks like power throttling of a background process, not suspension. The process kept running between callbacks: worker threads woke promptly on notify, and periodic frames from the server were processed.
- **`GetKeepAlivePayload` was not called once in more than 5 minutes.** Don't rely on it as a wake-up or keepalive source; the protocol's own timers must send keepalives.
- **Truly idle** (server silent, only OS background chatter, 5 min): 1 s timer gaps reached **14 s**. Only 130 of about 300 ticks fired, averaging about 4.4 s apart. The tunnel worked immediately afterwards (1 ms ping, no loss).
- Calling `SetProcessInformation(ProcessPowerThrottling)` with EXECUTION_SPEED and IGNORE_TIMER_RESOLUTION set to "not throttled" succeeded, but **did not change the gaps** (maximum still 14 s). The delays come from the platform's scheduling of the background host, not EcoQoS.
- Consequence: protocol timers can fire up to about 14 s late while idle. openvpn3's client ping (`ping 10`) may slip to about 24 s, which is still well within typical `ping-restart 60/120` / `keepalive 10 120`. Configurations with a server `ping-restart` below about 30 s are at risk. Document this and log a warning when a server pushes one.

### e. Credentials

- `channel.RequestCredentialsAsync(VpnCredentialType::UsernamePassword)` is called inside `Connect`. The result's `PasskeyCredential()` gives the credentials: call `RetrievePassword()` first, then read `UserName()` / `Password()`.
- **Connect from Settings:** the system credential dialog appears even though the plug-in runs in the hidden app-container host. `Connect` blocks while the user types (7.2 s here), then continues. Verified with a real user.
- **`rasdial <profile> <user> <password>`:** the credentials are returned immediately with no UI. This is useful for scripted tests of username/password auth.
- **`rasdial <profile>` with no credentials:** returns within about 25 ms with no credential object and no prompt. Treat that as "no credentials". Fail with `SetErrorMessage` and don't retry.
- Not measured: whether time spent in the prompt counts toward the roughly 95 s `Connect` limit. A user who leaves the dialog open for a long time could hit it. Run the protocol deadline **after** credentials are obtained, and test a long-open prompt in Phase 4.

### f. `Connect` duration

- Blocking `Connect` for 45 s before `Start` works (`Start` returned at 45.3 s).
- Blocking for 120 s does not: at about **95 s** rasdial reports error 628 and **the host process is terminated** (a new PID handles the next attempt). The platform then **retries `Connect` by itself about every 95 s**, even after rasdial has given up. This continued until the profile was disconnected and the stuck host killed.
- Budget: the whole handshake, including any credential prompt, must finish well within about 90 s. Use an internal timeout (for example 60 s) and fail cleanly with `SetErrorMessage`, so the host is never killed.

### g. Routing for `redirect-gateway`

- Profile `SplitTunneling=true`. Routes: inclusion `0.0.0.0/1` + `128.0.0.0/1`, exclusion `<server>/32`.
- Results:
  - `Find-NetRoute 1.1.1.1` → VPN interface.
  - Server → physical interface (the exclusion becomes a `/32` route on that interface).
  - LAN gateway → Wi-Fi (the on-link /24 is more specific).
- The tunnel kept working throughout. The physical `0.0.0.0/0` route stays in place but loses to the `/1` pair.
- **Decision (after review): this mechanism is *not* used.** The Windows profile's `SplitTunneling` flag is authoritative, not the server's `redirect-gateway`. The plug-in never turns `redirect-gateway` into routes:
  - `SplitTunneling=false` (force tunnel): Windows routes everything into the VPN itself. The WireGuard project verified that it keeps the endpoint's own traffic outside. The plug-in still passes pushed routes and excludes.
  - `SplitTunneling=true`: only the server's pushed routes (`route` / `route-ipv6`) go into the tunnel. A pushed `redirect-gateway` is ignored, logged, and reported to the app ("server requested full tunnel; profile is split").
  - The plug-in doesn't need to read the flag (`VpnChannelConfiguration` doesn't expose it). Leaving out `/0` and the `/1` pairs is enough, because the platform enforces force tunnel itself.
- **Update (2026-12-18): per-profile "Use server default" mode added**, using this mechanism. The envelope carries `<Routing>server</Routing>` (a child of the root, so it survives the platform's `<ConnectionDetails>` injection), the app stores the profile with `SplitTunneling=true`, and the plug-in turns a pushed `redirect-gateway` into the `/1` pairs (IPv6 `::/1` + `8000::/1` too, also when an IPv4-only tunnel uses the drop-IPv6 placeholder). Profiles without the element keep the flag-authoritative behaviour above. New profiles default to server mode; manual mode defaults to full tunnel.

### h. openvpn3 in the plug-in DLL

- vcpkg manifest with a custom triplet (`x64-windows-static-ovpn`: static CRT, static libraries, `OPENSSL_NO_AUTOLOAD_CONFIG`). openvpn3's own `deps/vcpkg-ports` overlay is required for its patched asio. Dependencies: `asio fmt lz4 openssl tap-windows6`.
- Build requirements:
  - `ovpncli.cpp` + `openvpn/crypto/data_epoch.cpp` are compiled into the DLL, with `OPENVPN_EXTERNAL_TUN_FACTORY` and `OPENVPN_EXTERNAL_TRANSPORT_FACTORY` defined, plus the usual openvpn3 defines (`ASIO_STANDALONE USE_ASIO HAVE_LZ4 USE_OPENSSL ASIO_DISABLE_LOCAL_SOCKETS`).
  - **Don't define `UNICODE`** for openvpn3 translation units. Its Windows code calls the ANSI Win32 APIs.
  - **`tap-windows.h` is still needed** even though no TAP code is used, because `openvpn/transport/dco.hpp` includes the Windows tun headers unconditionally.
  - Use the logging include order from `test/ovpncli/cli.cpp` (`OPENVPN_LOG_GLOBAL` + `logbasesimple.hpp` before `ovpncli.cpp`).
- Result: an 11.5 MB DLL whose imports are only system DLLs. `OpenVPNClientHelper::eval_config` runs inside the app container in about 1 ms and parses a sample profile.
- openvpn3 commit used for these findings: `bf2607317d0f45658a51781e8d8ee21abe85f1ba`. The build now pins openvpn3 as the `external/openvpn3` submodule, following tagged releases (first pin: `release/3.11.8`, which builds and passes the unit tests).

## Consequences for the design

1. The threaded design holds: openvpn3 runs its own `io_context` on a worker thread and writes output with Append + Flush. Platform callbacks copy data, return buffers, and post into the engine.
2. `Encapsulate` must re-append each consumed buffer to `packets`. The transport/tun writers must flush every N appends and handle pool exhaustion.
3. Pre-Start: UDP keeps `MessageReceived` until `Start` returns and forwards everything to the engine. TCP reads exactly one frame at a time and stops issuing reads once the engine starts tun setup.
4. Internal `Connect` deadline of about 60 s, below the platform's about 95 s kill.
5. No dependence on `GetKeepAlivePayload`. openvpn3's own ping timers carry keepalives; their jitter under throttling is a few seconds.
6. Test servers: TCP tests must use a non-local server (WSL). A Docker-Desktop port on the host's own IP works for UDP only.

---

# Phase 1 findings: openvpn3 core with external tun/transport

`src/core/` (`ovpn_core`) wraps `ClientAPI::OpenVPNClient`. External tun and transport factories forward through a `ChannelPort` interface. [`tests/core_harness.cpp`](../tests/core_harness.cpp) drives it over plain Winsock against an OpenVPN 2.6.23 server (Docker, outside the repo). It checks the tunnel with crafted ICMP echo requests.

| Scenario | Result |
|----------|--------|
| UDP, certificate + tls-crypt | Connects in about 20 ms. Pings to the server's tunnel IP and to a pushed route answer in about 1 ms. |
| TCP, certificate + tls-crypt | Connects in about 60 ms. About 0.8 ms RTT. |
| UDP, certificate + username/password | Connects. Wrong password → `AUTH_FAILED` (fatal) within 40 ms. No credentials → fails before connecting with a clear message. |
| Server `reneg-sec 90`, 200 s, UDP and TCP | 200/200 pings, 2 renegotiations each, no reconnects, no key errors on the server. |

What came out of it:

- **Logging:** with `OPENVPN_EXTERNAL_TUN_FACTORY`, `ovpncli.hpp` includes headers that use the log macros before `ovpncli.cpp` sets up its thread log, so compilation fails. Use openvpn3's `LogBase` mechanism (`#include <openvpn/log/logbase.hpp>` before `ovpncli.cpp`), with a thread-local `Log::Context` installed on the engine thread.
- **Pushed settings:** `TunProp::configure_builder` into a `TunBuilderCapture` gives everything `VpnChannel.Start` needs (addresses, routes, redirect-gateway flag, DNS servers, domains, MTU). openvpn3 reports `dhcp-option DOMAIN` as a split-DNS domain of the DNS server. The pushed `tun-mtu` is 1500, so the plug-in must clamp to 1400.
- **TCP framing:** don't feed arbitrary chunks into openvpn3's `PacketStream`. It expects frame-prepared buffers and fails with `buffer_full` on large control packets that span chunks. That surfaced during a renegotiation. Use a plain 2-byte-length reassembler, then deliver each packet in a buffer prepared with `Frame::READ_LINK_TCP`.
- **Client-side `reneg-sec` doesn't make openvpn3 renegotiate.** Test renegotiation from the server instead.
- **Key switch-over delay:** after a renegotiation, an openvpn3 client keeps transmitting on the old key for `become-primary = min(hand-window, reneg-sec/2)`, which is 60 s with defaults. With a server `reneg-sec` below about 60 s, the server retires the old key first, and data is dropped as "TLS keys are out of sync". openvpn3's own reference CLI (`BUILD_OVPNCLI_REF=ON`, built-in transport) behaves the same way, so this is core behaviour, not the plug-in. Test servers should use `reneg-sec` of at least 90. Real servers default to 3600.
- **Reference CLI:** `ovpncli_ref` (openvpn3's `test/ovpncli/cli.cpp` with a null tun) is useful for telling core behaviour apart from integration bugs.

---

# Phase 2 findings: the plug-in in the VPN platform

`src/plugin/` (`ovpn_plugin.dll`, `IVpnPlugIn` + `ChannelPort` over `VpnChannel`), `src/host/` (hidden app-container host), `package/AppxManifest.xml`. Registered loose with [`tools/Register-Dev.ps1`](../tools/Register-Dev.ps1), which also creates profiles from `.ovpn` files. Verified against the OpenVPN 2.6.23 test server:

| Scenario | Result |
|----------|--------|
| UDP, split tunnel | Connects in about 0.3 s. Server tunnel IP and pushed route reachable (<1 ms). Pushed `dhcp-option DNS` + `DOMAIN` become an NRPT rule for `.test.internal`. Internet stays on the physical interface. |
| TCP, split tunnel | Connects in about 0.3 s. Pre-Start frame reader and handoff work. |
| Force tunnel (`SplitTunneling=false`) | Everything routes into the VPN, the server endpoint stays outside, and pushed routes work. The plug-in adds no catch-all routes. |
| Username/password | `rasdial <profile> <user> <pass>` connects. A wrong password gives "The server rejected the username or password." |
| Profile with `<OpenVPN/>` (as created in Settings) | Fails with "This VPN profile has no OpenVPN configuration yet…" |
| 3× disconnect/connect | Clean. |
| 50k × 1200-byte UDP flood into the tunnel | No errors. The queue cap drops the excess. Tunnel healthy afterwards (1 ms ping). |
| Server restart, UDP | openvpn3 notices at `ping-restart` (about 62 s with this server), reconnects over the same socket, gets identical settings, and the channel stays up. |
| Server restart, TCP | The platform calls `Connect` itself (`FAST RECONNECT`). With a 2 s delay it reconnects in about 2.1 s. |

What came out of it:

- **`VpnChannel.Start` failed with E_OUTOFMEMORY** ("bad allocation") at first. What changed between failing and working:
  - null instead of an empty IPv6 address list;
  - route lists set only when non-empty;
  - an empty (not null) proxy list in `VpnNamespaceInfo`;
  - `maxFrameSize` 1499 instead of 1500.
  
  Not bisected; all four are kept.
- **Crash: a WinRT exception through openvpn3.** A pre-Start socket write threw `winrt::hresult_error`, which isn't a `std::exception`. It escaped openvpn3's handlers and the engine thread, so `std::terminate` ran (0xc0000409). Windows restarted the host, which hid it. Fix: every `ChannelPort` method rethrows WinRT errors as `std::runtime_error`, and the core catches `(...)` at every call into the port.
- **The platform's `ConnectionDetails`:** a user connect is `ConnectionType=NO CONNECTION, Attempts=0`. A reconnect after the TCP stream breaks is `FAST RECONNECT, Attempts=1`, about 0.5 s after the reset. If that `Connect` fails, the platform calls `Disconnect` and does **not** retry, with or without `SetErrorMessage`.
- **Only one transport per `Connect`.** Before `Start`, both `ReplaceAndAssociateTransport` (with a null or a shared context object) and a second `AddAndAssociateTransport` fail. The latter succeeds, but `Start` then returns `E_INVALIDARG`. So a TCP connection that breaks before `Start` can't be retried inside `Connect`. The plug-in aborts at once (the reader sees the close, or openvpn3 reports `RECONNECTING`) instead of letting openvpn3 retry over a dead stream until the deadline.
- **TCP `FAST RECONNECT` heuristic:** wait 2 s before associating the socket. That covers a typical server restart. Longer outages leave the VPN disconnected, as with the platform's own behaviour.
- When a newer `Connect` replaces one still in progress, the older one exits quietly, without `SetErrorMessage` or a status write.
- UDP server restarts take until `ping-restart` to detect, because the test server doesn't send `explicit-exit-notify`. Real deployments that send it trigger a `RESTART` immediately.

---

# Phase 4 findings: username and password

Tested with the real plug-in and the test server's `auth-user-pass-verify` user.

- **The prompt works from the background host.** `RequestCredentialsAsync(UsernamePassword)` shows the Windows credential dialog; with the right password the tunnel was up in 6.6 s, prompt time included.
- **Time spent in the prompt does not count toward the roughly 95 s `Connect` limit.** A prompt left open for 5 minutes did not get the host killed. The plug-in's own 60 s protocol deadline starts only after credentials arrive.
- **The platform gives up after exactly 5 minutes:** `RequestCredentialsAsync` returns null, **but the dialog stays on screen.** Credentials typed into it afterwards go nowhere. The plug-in reports "The username and password prompt timed out. Close it and connect again." (a quick null, e.g. Cancel, reports "No username and password were entered.").
- A wrong password ends with openvpn3's `AUTH_FAILED` (`retryOnAuthFailed = false`), shown as "The server rejected the username or password."
- openvpn3 keeps the credentials (and any server `auth-token`) for renegotiation; no second prompt appears at `reneg-sec`.
- **Saved credentials work.** Settings → VPN → the profile → Advanced options → Edit → "Remember my sign-in info" sets the profile's `RememberCredential` and stores the username and password. `RequestCredentialsAsync` then returns them in about 1 ms without a prompt (also for plain `rasdial <profile>`); the first connect after ticking it takes the prompt as usual. The app's `SetByThirdParty` update leaves `RememberCredential` unchanged. `Set-VpnConnection -RememberCredential` on a plug-in profile failed (error 621, "could not open the phone book file") while Settings was open.
- The plug-in logs what it receives (time taken, username, password **length**, never the password).
- **Username/password-only profiles** (no `cert`/`key`, server with `verify-client-cert none`) fail in openvpn3 with "missing External PKI alias": it treats a missing cert or key as External PKI unless the profile says `setenv CLIENT_CERT 0`. OpenVPN 2 connects without a client certificate instead. The plug-in does the same by setting `disableClientCert` when the profile has neither and uses `auth-user-pass`, and the validator rejects `pkcs12`, `cryptoapicert`, External PKI and half-present cert/key with a clear reason.

---

# Phase 5 findings: the management app

`app/` is a WinUI 3 (.NET 10, self-contained) app. It owns the package manifest (the full-trust app plus the hidden plug-in host) and builds the native code through CMake. [`tools/Register-Dev.ps1`](../tools/Register-Dev.ps1) builds it and registers the output loose. [`tools/uia/Test-App.ps1`](../tools/uia/Test-App.ps1) runs 26 UI Automation checks; all pass:

- connect and disconnect from the app;
- split-tunnel edits saved through CIM;
- rename (blocked while connected, Disconnect still allowed with unsaved edits);
- invalid configurations rejected;
- a Settings-created profile with no configuration detected and fixed;
- import through the file picker;
- delete with confirmation.

- **Profiles:** CIM `PS_VpnConnection` (`NewByThirdParty` / `SetByThirdParty` / `Get` / `Remove`) through `Microsoft.Management.Infrastructure` 3.0.0, as in the WireGuard project. `Get` returns the stored `CustomConfiguration`, including the platform-injected `<ConnectionDetails>`. The app reads it back with the plug-in's own parser (`ovpn_extract_config`).
- **One validator:** the app P/Invokes `ovpn_check_config` / `ovpn_wrap_config` / `ovpn_extract_config` from `ovpn_plugin.dll`, which run openvpn3's `eval_config` and the same envelope code. `LibraryImport` needs `AllowUnsafeBlocks`.
- **WinUI `TextBox` returns `\r` line breaks** for text set with `\n`. Normalize before comparing or storing, or every profile looks edited.
- **Loose registration** needs `Assets\*.png` copied to the output (`CopyToOutputDirectory`). The build recipe alone isn't enough.
- **The file picker on build 26300 doesn't expose the filename box to UI Automation.** The Win32 `Edit` with control id 1148 is still there: `WM_SETTEXT` plus `WM_COMMAND IDOK` drives it (`Complete-OpenDialog` in `tools/uia/Uia.psm1`).
- **Throughput** through the plug-in (iperf3, test server in Docker on the same machine): UDP 340 Mbit/s up / 216 down, TCP 300 / 323.

---

# Phase 6: packaging and CI

- **Signed MSIX:** [`tools/Build-Msix.ps1`](../tools/Build-Msix.ps1) builds with `GenerateAppxPackageOnBuild`, unsigned (the packaging task can't use a password-protected PFX, APPX0105), then signs with `signtool` from the pinned `Microsoft.Windows.SDK.BuildTools` package. It checks before building that the certificate subject equals the manifest `Publisher`. Output: `out\msix\<Platform>\…\*.msix`, about 71 MB for x64. Nearly all of that is the self-contained .NET and WinUI runtime; the plug-in DLL is 12 MB.
- **Test certificate:** [`tools/New-DevCertificate.ps1`](../tools/New-DevCertificate.ps1) writes `out\cert\OvpnPluginDev.pfx` / `.cer` (`CN=OvpnPluginDev`, code-signing EKU) and removes the key from the user store. To install a package signed with it, an administrator imports the `.cer` into `LocalMachine\TrustedPeople`. The signed package has the same identity and package family as the loose dev registration, so existing profiles keep working; remove the dev registration first. **Verified:** the signed package installed into `WindowsApps` (`SignatureKind` Developer); the UDP, TCP and user/pass profiles connected and passed traffic, and all 26 UI Automation checks passed. Removing the package deletes its `LocalState` (plug-in log, last-connect status, app error log).
- **A fresh clone builds from `dotnet build`:** the app's `NativeBuild` target configures the CMake preset when `build.ninja` is missing, then builds it. openvpn3 must be checked out next to the repo at the pinned commit (`bf2607317d0f45658a51781e8d8ee21abe85f1ba`).
- **ARM64:** `arm64` preset and `arm64-windows-static-ovpn` triplet; `tools\vsdev.cmd` selects the x64-hosted ARM64 cross compiler when `OVPN_ARCH=arm64` (the app build sets it from `Platform`). **`vcvarsamd64_arm64.bat` reports success without the ARM64 tools and leaves the x64 compiler on `PATH`**, so `vsdev.cmd` checks for `Hostx64\arm64\cl.exe` itself. **Built locally** with the "MSVC ARM64 build tools" installed: about 6 minutes cold (vcpkg ports included), a 70 MB package declaring `arm64`, and the DLL and host exe are PE machine `0xAA64`. Not run on ARM64 hardware.
- **CI:** [`.github/workflows/build.yml`](../.github/workflows/build.yml) builds x64 and ARM64. It checks out openvpn3 at the pinned commit beside the repo, caches vcpkg binaries per platform (`VCPKG_DEFAULT_BINARY_CACHE` with `actions/cache`), runs the unit tests on x64 and uploads the MSIX. It signs when the secrets `OVPN_CERT_PFX_BASE64` and `OVPN_CERT_PASSWORD` exist and builds unsigned otherwise. **Verified on GitHub Actions** (`windows-2025`, which has Visual Studio 2026): both jobs passed on the first run, about 18 minutes each with a cold vcpkg cache; unit tests passed; unsigned x64 (71 MB) and ARM64 (70 MB) packages uploaded. The vcpkg binary cache is about 80 MB per platform.

---

# Routing found with a real server (redirect-gateway, NAT64 network)

A server that pushes only `redirect-gateway def1`, a /30 tunnel address and `dhcp-option DNS`/`DOMAIN` (no `route`), used from a dual-stack network with NAT64:

- **Force tunnel leaked IPv6.** With an IPv4-only tunnel, Windows routes IPv4 into the VPN but leaves IPv6 on the physical interface. On a NAT64 network nearly every site has an IPv6 (synthesized) address, so most traffic bypassed the VPN. **Fix:** when the server assigns no IPv6, the plug-in gives the interface a random ULA placeholder (`fdxx:xxxx:xxxx::1`) and drops IPv6 packets in `Encapsulate`. Verified: with force tunnel `::/0` then goes into the VPN and IPv6 requests fail instead of leaking; with split tunnel IPv6 stays local. The ULA source also makes Windows prefer IPv4 destinations (RFC 6724). The server's own address gets an exclusion route (/32 or /128), since it may be IPv6 while the tunnel is IPv4-only.
- **Split tunnel couldn't resolve internal names:** the pushed DNS server (10.200.0.53) wasn't inside the /30, so NRPT queries for `.corp.example` went out of the physical interface. **Fix:** host routes into the tunnel for every pushed DNS server.
- **Split tunnel reaches only networks with a route:** the server's pushed `route` / `route-ipv6`, and the profile's own `route` / `route-ipv6` lines, which openvpn3 merges with the pushed ones (`route 10.200.0.0 255.255.0.0`; `route X Y net_gateway` becomes an exclusion). Verified end to end: profile routes and a pushed route all go into the tunnel, the `net_gateway` route is excluded, other traffic stays local. By design the profile flag wins over `redirect-gateway`, so a redirect-gateway server with no `route` pushes needs one of the two.
- Wi-Fi's own DNS servers are on-link, so they stay outside the tunnel in force mode; names outside the pushed domains still resolve through them.
- **DNS follows openvpn3's Windows client:** pushed `dhcp-option DOMAIN` names are split DNS, unless the server pushes `redirect-gateway` for the DNS servers' address family (or pushes no domains); then the VPN's DNS servers answer all names (NRPT `.`), with the domains kept as extra entries so they stay in the suffix search list. Before this, a redirect-gateway server's DNS only answered `.corp.example` and every other name went to the local router, even in force tunnel. Routing still follows the profile flag; DNS follows the server.
- **`nslookup` is not a valid test.** It ignores the NRPT and queries the preferred interface's own DNS servers. The platform leaves the VPN interface's server list empty for IPv4 and `::` for IPv6 (it has IPv6 once the placeholder is assigned), so `nslookup` fails while `Resolve-DnsName`, `ping` and applications resolve through the NRPT.
