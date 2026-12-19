// IVpnPlugIn: binds an ovpn::Session (openvpn3) to the platform's VpnChannel.
//
// Platform rules applied here come from docs/FINDINGS.md (Phase 0):
//  * The handshake runs on the associated socket before VpnChannel.Start (UDP: MessageReceived
//    kept until Start returns; TCP: read one frame at a time, stop once tunnel setup begins).
//  * After Start, output goes through Append*PacketBuffer + Flush* from the engine thread;
//    flush every kFlushEvery buffers and on pool exhaustion.
//  * Encapsulate re-appends every consumed buffer to its input list, returning it to the pool.
//  * Connect gives up after ~60 s, well before the platform kills the host (~95 s).
//  * Routing follows the profile's SplitTunneling flag: redirect-gateway is not turned into
//    routes (with force tunnel, Windows routes everything itself), unless the profile says
//    <Routing>server</Routing> ("use server default"). Then the app stores it as split tunnel and
//    a pushed redirect-gateway becomes the 0.0.0.0/1 + 128.0.0.0/1 pair (FINDINGS g).

#include "config_xml.hpp"
#include "diag.hpp"
#include "session.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Networking.h>
#include <winrt/Windows.Networking.Connectivity.h>
#include <winrt/Windows.Networking.Sockets.h>
#include <winrt/Windows.Networking.Vpn.h>
#include <winrt/Windows.Security.Credentials.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

using namespace winrt;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Foundation::Collections;
using namespace winrt::Windows::Networking;
using namespace winrt::Windows::Networking::Sockets;
using namespace winrt::Windows::Networking::Vpn;
using namespace winrt::Windows::Storage::Streams;

namespace ovpn::plugin {

using diag::narrow;
using diag::widen;

namespace {

constexpr int kFlushEvery = 64;
constexpr uint32_t kMaxMtu = 1400; // the platform clamps the interface MTU to 1400 anyway
constexpr uint32_t kFrameOverhead = 100;
constexpr uint32_t kMaxFrame = 1499; // must stay below the platform's 1500 limit
constexpr auto kConnectDeadline = std::chrono::seconds(60);
constexpr auto kTcpReconnectDelay = std::chrono::seconds(2);

// A user-facing failure raised inside Connect.
struct ConnectFailure
{
    std::string message;
};

std::string describe_current_exception()
{
    try
    {
        throw;
    }
    catch (const ConnectFailure &f)
    {
        return f.message;
    }
    catch (const hresult_error &e)
    {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08X", static_cast<unsigned>(e.code().value));
        return std::string(code) + " " + narrow(e.message().c_str());
    }
    catch (const std::exception &e)
    {
        return e.what();
    }
    catch (...)
    {
        return "unknown error";
    }
}

template <typename F>
void guarded(const char *where, F &&f)
{
    try
    {
        f();
    }
    catch (...)
    {
        diag::log(std::string("ERROR in ") + where + ": " + describe_current_exception());
    }
}

// ChannelPort methods run inside openvpn3 on the engine thread, which only tolerates
// std::exception: rethrow WinRT errors as std::runtime_error.
template <typename F>
auto std_errors(F &&f) -> decltype(f())
{
    try
    {
        return f();
    }
    catch (const hresult_error &)
    {
        throw std::runtime_error(describe_current_exception());
    }
}

// Network address of ip/prefix, e.g. 10.66.0.2/24 -> 10.66.0.0.
std::string network_of(const std::string &ip, int prefix, bool v6)
{
    uint8_t b[16] = {};
    const int len = v6 ? 16 : 4;
    if (inet_pton(v6 ? AF_INET6 : AF_INET, ip.c_str(), b) != 1)
        return ip;
    for (int i = 0; i < len; ++i)
    {
        const int bits = std::clamp(prefix - i * 8, 0, 8);
        b[i] &= static_cast<uint8_t>(0xff << (8 - bits));
    }
    char out[INET6_ADDRSTRLEN];
    inet_ntop(v6 ? AF_INET6 : AF_INET, b, out, sizeof out);
    return out;
}

HostName host(const std::string &s)
{
    return HostName(widen(s));
}

bool same_settings(const TunSettings &a, const TunSettings &b)
{
    auto routes_eq = [](const std::vector<Route> &x, const std::vector<Route> &y) {
        if (x.size() != y.size())
            return false;
        for (size_t i = 0; i < x.size(); ++i)
            if (x[i].address != y[i].address || x[i].prefix != y[i].prefix || x[i].ipv6 != y[i].ipv6)
                return false;
        return true;
    };
    return a.ipv4 == b.ipv4 && a.ipv4_prefix == b.ipv4_prefix && a.ipv6 == b.ipv6 && a.ipv6_prefix == b.ipv6_prefix &&
           routes_eq(a.include_routes, b.include_routes) && routes_eq(a.exclude_routes, b.exclude_routes) && a.dns_servers == b.dns_servers &&
           a.split_dns_domains == b.split_dns_domains && a.search_domains == b.search_domains &&
           a.redirect_gateway_ipv4 == b.redirect_gateway_ipv4 && a.redirect_gateway_ipv6 == b.redirect_gateway_ipv6;
}

std::string friendly_error(const std::string &err)
{
    if (err.rfind("AUTH_FAILED", 0) == 0)
        return "The server rejected the username or password.";
    if (err.rfind("CONNECTION_TIMEOUT", 0) == 0 || err.rfind("Timed out", 0) == 0)
        return "Timed out connecting to the OpenVPN server.";
    if (err.rfind("CERT_VERIFY_FAIL", 0) == 0 || err.find("VERIFY") != std::string::npos)
        return "The server's certificate could not be verified: " + err;
    return "Could not connect: " + err;
}

// --------------------------------------------------------------------------- Connection

class Connection : public ChannelPort, public std::enable_shared_from_this<Connection>
{
  public:
    Connection(VpnChannel channel, bool tcp, bool server_routing)
        : channel_(std::move(channel)), tcp_(tcp), server_routing_(server_routing)
    {
    }

    ~Connection() override
    {
        shutdown();
    }

    std::unique_ptr<Session> session;
    std::string notes; // shown to the user by the app (last-connect.txt)

    // Creates, associates and connects the transport socket. Call before session->start().
    void open(const HostName &server, const std::string &port)
    {
        if (tcp_)
        {
            tcp_socket_ = StreamSocket();
            channel_.AddAndAssociateTransport(tcp_socket_, nullptr);
            tcp_socket_.Control().NoDelay(true);
            tcp_socket_.ConnectAsync(server, widen(port)).get();
        }
        else
        {
            udp_socket_ = DatagramSocket();
            std::weak_ptr<Connection> weak = weak_from_this();
            // Registered before association; kept until Start returns (FINDINGS b).
            msg_token_ = udp_socket_.MessageReceived([weak](DatagramSocket const &, DatagramSocketMessageReceivedEventArgs const &args) {
                guarded("MessageReceived", [&] {
                    auto self = weak.lock();
                    if (!self || !self->session)
                        return;
                    auto reader = args.GetDataReader();
                    std::vector<uint8_t> v(reader.UnconsumedBufferLength());
                    reader.ReadBytes(v);
                    self->trace_prestart("recv", v.data(), v.size());
                    self->session->on_server_bytes(v.data(), v.size());
                });
            });
            channel_.AddAndAssociateTransport(udp_socket_, nullptr);
            udp_socket_.ConnectAsync(server, widen(port)).get();
        }
        server_ip_ = narrow(remote_address().CanonicalName().c_str());
        diag::log(std::string("transport connected: ") + (tcp_ ? "tcp " : "udp ") + server_ip_ + ":" + port);
    }

    // TCP: reads whole frames from the socket until openvpn3 starts tunnel setup, so no read is
    // outstanding when VpnChannel.Start takes over the stream (FINDINGS b).
    void start_tcp_reader()
    {
        auto self = shared_from_this();
        tcp_reader_ = std::thread([self] {
            try
            {
                auto in = self->tcp_socket_.InputStream();
                while (!self->closing_ && !self->session->tunnel_starting() && !self->session->ended())
                {
                    auto frame = self->read_exact(in, 2);
                    const uint32_t n = (frame[0] << 8) | frame[1];
                    auto body = self->read_exact(in, n);
                    frame.insert(frame.end(), body.begin(), body.end());
                    self->trace_prestart("recv", frame.data(), frame.size());
                    self->session->on_server_bytes_sync(frame.data(), frame.size());
                }
            }
            catch (...)
            {
                // The stream is gone before Start: openvpn3 can't reconnect over it, so fail
                // now and let the platform call Connect again.
                const std::string why = describe_current_exception();
                diag::log("tcp pre-start reader: " + why);
                if (!self->closing_ && !self->session->tunnel_starting())
                    self->session->abort("the server closed the connection");
            }
            diag::log("tcp pre-start reader finished");
        });
    }

    // Stops the session and releases the transport. Idempotent; never call on the engine thread.
    void shutdown()
    {
        closing_ = true;
        if (session)
        {
            session->stop();
            session.reset(); // joins the engine thread
        }
        if (udp_socket_ && msg_token_)
        {
            guarded("revoke MessageReceived", [&] { udp_socket_.MessageReceived(msg_token_); });
            msg_token_ = {};
        }
        if (!started_)
        {
            // Before Start we still own the socket; closing it also ends a blocked TCP read.
            guarded("close socket", [&] {
                if (tcp_socket_)
                    tcp_socket_.Close();
                if (udp_socket_)
                    udp_socket_.Close();
            });
        }
        if (tcp_reader_.joinable())
        {
            if (tcp_reader_.get_id() == std::this_thread::get_id())
                tcp_reader_.detach();
            else
                tcp_reader_.join();
        }
    }

    bool tcp() const
    {
        return tcp_;
    }

    // The handshake before Start is a handful of datagrams: log each one's size and OpenVPN
    // opcode, so a stalled handshake shows which side stopped (P_CONTROL_V1 = 4, P_ACK_V1 = 5,
    // P_CONTROL_HARD_RESET_CLIENT_V2 = 7, _SERVER_V2 = 8).
    void trace_prestart(const char *what, const uint8_t *data, size_t len)
    {
        if (started_)
            return;
        const size_t op = tcp_ ? 2 : 0;
        diag::log(std::string("pre-start ") + what + " " + std::to_string(len) + " bytes, opcode " +
                  (len > op ? std::to_string(data[op] >> 3) : std::string("?")));
    }

    // ---- ChannelPort (engine thread) ----

    void engine_thread_init() override
    {
        try
        {
            init_apartment(apartment_type::multi_threaded);
        }
        catch (const hresult_error &)
        {
            // already initialised
        }
    }

    std::string server_address() override
    {
        return server_ip_;
    }

    void send_to_server(const uint8_t *data, size_t len) override
    {
        std_errors([&] {
            if (!started_)
            {
                // Pre-Start: we own the socket.
                Buffer b(static_cast<uint32_t>(len));
                std::memcpy(b.data(), data, len);
                b.Length(static_cast<uint32_t>(len));
                auto out = tcp_ ? tcp_socket_.OutputStream() : udp_socket_.OutputStream();
                const uint32_t written = out.WriteAsync(b).get();
                trace_prestart(written == len ? "sent" : "SHORT WRITE", data, len);
                return;
            }
            auto pb = get_buffer(true);
            fill(pb, data, len);
            channel_.AppendVpnSendPacketBuffer(pb);
            if (++pending_send_ >= kFlushEvery)
                flush();
        });
    }

    void inject_packet(const uint8_t *data, size_t len) override
    {
        std_errors([&] {
            if (!started_)
                return;
            auto pb = get_buffer(false);
            fill(pb, data, len);
            channel_.AppendVpnReceivePacketBuffer(pb);
            if (++pending_recv_ >= kFlushEvery)
                flush();
        });
    }

    void flush() override
    {
        std_errors([&] {
            if (pending_send_)
            {
                pending_send_ = 0;
                channel_.FlushVpnSendPacketBuffers();
            }
            if (pending_recv_)
            {
                pending_recv_ = 0;
                channel_.FlushVpnReceivePacketBuffers();
            }
        });
    }

    void start_tunnel(const TunSettings &ts) override
    {
        std_errors([&] { start_tunnel_impl(ts); });
    }

    void log(const std::string &line) override
    {
        diag::log(line);
    }

    void on_event(const std::string &name, const std::string &info, bool, bool) override
    {
        if (closing_)
            return;
        if (!started_)
        {
            // Pre-Start TCP: a reconnect would reuse a stream that is already broken.
            if (tcp_ && name == "RECONNECTING" && session)
                session->abort("lost the connection to the server");
            return;
        }
        const bool ended = name == "SESSION_ENDED";
        // A TCP stream owned by the platform can't carry a new session after a reconnect.
        const bool tcp_reconnect = tcp_ && name == "RECONNECTING";
        if (!ended && !tcp_reconnect)
            return;
        closing_ = true;
        diag::log("tunnel lost (" + name + (info.empty() ? "" : ": " + info) + "); stopping the channel");
        diag::write_status(false, "Disconnected: " + (info.empty() ? name : info));
        if (tcp_reconnect && session)
            session->stop();
        // Stop off the engine thread: the platform calls Disconnect, which joins the engine.
        std::thread([channel = channel_] { guarded("VpnChannel.Stop", [&] { channel.Stop(); }); }).detach();
    }

  private:
    void start_tunnel_impl(const TunSettings &ts)
    {
        if (started_)
        {
            // Reconnect inside a live channel: fine if nothing changed.
            if (active_ && same_settings(*active_, ts))
            {
                diag::log("reconnected with unchanged tunnel settings");
                return;
            }
            throw std::runtime_error("the server changed the tunnel settings; the VPN must reconnect");
        }

        auto v4 = single_threaded_vector<HostName>();
        auto v6 = single_threaded_vector<HostName>();
        if (!ts.ipv4.empty())
            v4.Append(host(ts.ipv4));
        if (!ts.ipv6.empty())
            v6.Append(host(ts.ipv6));
        if (v4.Size() == 0 && v6.Size() == 0)
            throw std::runtime_error("the server did not assign a tunnel address");
        // No IPv6 in the tunnel: give the interface a private placeholder address anyway. With
        // force tunnel, Windows then routes IPv6 into the VPN too, where Encapsulate drops it, so
        // IPv6 can't bypass the tunnel (it otherwise does on dual-stack and NAT64 networks) and
        // apps fall back to IPv4 through it. With split tunnel nothing changes: no IPv6 routes.
        // A ULA source also makes Windows sort IPv4 destinations first (RFC 6724).
        if (ts.ipv6.empty())
        {
            const std::string placeholder = ula_placeholder();
            v6.Append(host(placeholder));
            drop_ipv6_ = true;
            diag::log("no IPv6 in the tunnel: placeholder " + placeholder + ", IPv6 from the OS is dropped");
        }

        VpnRouteAssignment routes;
        auto inc4 = single_threaded_vector<VpnRoute>(), inc6 = single_threaded_vector<VpnRoute>();
        auto exc4 = single_threaded_vector<VpnRoute>(), exc6 = single_threaded_vector<VpnRoute>();
        // The tunnel's own subnet (e.g. topology subnet), so the server's tunnel address is reachable.
        if (!ts.ipv4.empty() && ts.ipv4_prefix > 0 && ts.ipv4_prefix < 32)
            inc4.Append(VpnRoute(host(network_of(ts.ipv4, ts.ipv4_prefix, false)), static_cast<uint8_t>(ts.ipv4_prefix)));
        if (!ts.ipv6.empty() && ts.ipv6_prefix > 0 && ts.ipv6_prefix < 128)
            inc6.Append(VpnRoute(host(network_of(ts.ipv6, ts.ipv6_prefix, true)), static_cast<uint8_t>(ts.ipv6_prefix)));
        for (const auto &r : ts.include_routes)
            (r.ipv6 ? inc6 : inc4).Append(VpnRoute(host(r.address), static_cast<uint8_t>(r.prefix)));
        for (const auto &r : ts.exclude_routes)
            (r.ipv6 ? exc6 : exc4).Append(VpnRoute(host(r.address), static_cast<uint8_t>(r.prefix)));
        // The pushed DNS servers must be reachable through the tunnel even when no pushed route
        // covers them (common with redirect-gateway servers), or split DNS can't work.
        for (const auto &d : ts.dns_servers)
        {
            const bool d6 = d.find(':') != std::string::npos;
            if (d6 ? !ts.ipv6.empty() : !ts.ipv4.empty())
                (d6 ? inc6 : inc4).Append(VpnRoute(host(d), static_cast<uint8_t>(d6 ? 128 : 32)));
        }
        // Keep the server itself outside the tunnel (it may be IPv6, e.g. NAT64, while the
        // tunnel is IPv4 only).
        if (!server_ip_.empty())
        {
            const bool s6 = server_ip_.find(':') != std::string::npos;
            (s6 ? exc6 : exc4).Append(VpnRoute(host(server_ip_), static_cast<uint8_t>(s6 ? 128 : 32)));
        }
        if (server_routing_)
        {
            // "Use server default": the profile is stored as split tunnel, so a redirect-gateway
            // becomes routes that beat the physical default route. The server itself is already
            // excluded above. An IPv4-only tunnel also takes IPv6 (into the placeholder, where
            // Encapsulate drops it), as force tunnel does, so IPv6 can't bypass it.
            const bool all4 = ts.redirect_gateway_ipv4;
            const bool all6 = ts.redirect_gateway_ipv6 || (ts.redirect_gateway_ipv4 && drop_ipv6_);
            if (all4)
            {
                inc4.Append(VpnRoute(host("0.0.0.0"), 1));
                inc4.Append(VpnRoute(host("128.0.0.0"), 1));
            }
            if (all6)
            {
                inc6.Append(VpnRoute(host("::"), 1));
                inc6.Append(VpnRoute(host("8000::"), 1));
            }
            diag::log(std::string("routing follows the server: ") + (all4 || all6 ? "redirect-gateway" : "pushed routes only") +
                      (all4 ? " ipv4" : "") + (all6 ? " ipv6" : ""));
        }
        else if (ts.redirect_gateway_ipv4 || ts.redirect_gateway_ipv6)
        {
            diag::log("server requested redirect-gateway; routing follows the profile's split-tunneling setting");
            notes += "note: The server asked to route all traffic through the VPN. If this profile uses split tunneling, "
                     "only the server's routes go through the VPN. Turn on \"Use server default\" to follow the server.\n";
        }

        // Only set the lists that have entries.
        if (inc4.Size())
            routes.Ipv4InclusionRoutes(inc4);
        if (inc6.Size())
            routes.Ipv6InclusionRoutes(inc6);
        if (exc4.Size())
            routes.Ipv4ExclusionRoutes(exc4);
        if (exc6.Size())
            routes.Ipv6ExclusionRoutes(exc6);

        // DNS, as openvpn3's own Windows client does it (tun/win/client/tunsetup.hpp): pushed domains
        // are split DNS, unless the server redirects the gateway for that address family, or
        // pushed no domains; then the VPN's DNS servers answer all names ("."). Domain entries are
        // kept alongside "." because the platform also uses them as the DNS suffix search list.
        // DNS always follows the server's redirect-gateway, whatever the routing mode.
        VpnNamespaceAssignment ns;
        auto ns_list = single_threaded_vector<VpnNamespaceInfo>();
        if (!ts.dns_servers.empty())
        {
            auto make_servers = [&] {
                auto v = single_threaded_vector<HostName>();
                for (const auto &d : ts.dns_servers)
                    v.Append(host(d));
                return v;
            };
            const bool dns4 = std::any_of(ts.dns_servers.begin(), ts.dns_servers.end(), [](const std::string &d) { return d.find(':') == std::string::npos; });
            const bool dns6 = std::any_of(ts.dns_servers.begin(), ts.dns_servers.end(), [](const std::string &d) { return d.find(':') != std::string::npos; });
            const bool all_names = ts.split_dns_domains.empty() || (ts.redirect_gateway_ipv4 && dns4) || (ts.redirect_gateway_ipv6 && dns6);
            std::vector<std::string> names;
            if (all_names)
                names.push_back(".");
            for (const auto &d : ts.split_dns_domains)
                names.push_back("." + d);
            for (const auto &d : ts.search_domains)
                if (std::find(names.begin(), names.end(), "." + d) == names.end())
                    names.push_back("." + d);
            std::string list;
            for (const auto &n : names)
            {
                ns_list.Append(VpnNamespaceInfo(widen(n), make_servers(), single_threaded_vector<HostName>()));
                list += (list.empty() ? "" : " ") + n;
            }
            diag::log("DNS namespaces: " + list + (all_names ? " (all names through the VPN)" : " (split DNS)"));
        }
        ns.NamespaceList(ns_list);

        const uint32_t mtu = ts.mtu > 0 ? std::min<uint32_t>(ts.mtu, kMaxMtu) : kMaxMtu;
        const uint32_t max_frame = std::min<uint32_t>(mtu + kFrameOverhead, kMaxFrame);
        IInspectable transport = tcp_ ? IInspectable(tcp_socket_) : IInspectable(udp_socket_);

        diag::log("VpnChannel.Start ipv4=" + ts.ipv4 + " ipv6=" + ts.ipv6 + " routes+" + std::to_string(inc4.Size() + inc6.Size()) + " routes-" +
                  std::to_string(exc4.Size() + exc6.Size()) + " dns=" + std::to_string(ts.dns_servers.size()) + " mtu=" + std::to_string(mtu));
        channel_.Start(v4.Size() ? v4.GetView() : nullptr, v6.Size() ? v6.GetView() : nullptr, nullptr, routes, ns, mtu, max_frame, false,
                       transport, nullptr);
        started_ = true;
        active_ = ts;
        diag::log("VpnChannel.Start returned");

        if (udp_socket_ && msg_token_)
        {
            udp_socket_.MessageReceived(msg_token_); // the platform owns the socket now
            msg_token_ = {};
        }
    }

    // A random unique-local address (fdxx:xxxx:xxxx::1, RFC 4193) for the IPv6 placeholder.
    static std::string ula_placeholder()
    {
        uint8_t r[5];
        for (auto &x : r)
            x = static_cast<uint8_t>(std::rand() ^ (GetTickCount64() >> 3));
        char b[64];
        std::snprintf(b, sizeof b, "fd%02x:%02x%02x:%02x%02x::1", r[0], r[1], r[2], r[3], r[4]);
        return b;
    }

  public:
    // Called from Encapsulate: false if the packet is to be dropped instead of sent.
    bool accept_os_packet(const uint8_t *data, size_t len) const
    {
        return !(drop_ipv6_ && len > 0 && (data[0] >> 4) == 6);
    }

  private:
    HostName remote_address() const
    {
        return tcp_ ? tcp_socket_.Information().RemoteAddress() : udp_socket_.Information().RemoteAddress();
    }

    std::vector<uint8_t> read_exact(IInputStream const &in, uint32_t n)
    {
        std::vector<uint8_t> out;
        out.reserve(n);
        while (out.size() < n)
        {
            Buffer b(n - static_cast<uint32_t>(out.size()));
            auto r = in.ReadAsync(b, b.Capacity(), InputStreamOptions::None).get();
            if (r.Length() == 0)
                throw std::runtime_error("connection closed by the server");
            out.insert(out.end(), r.data(), r.data() + r.Length());
        }
        return out;
    }

    VpnPacketBuffer get_buffer(bool send)
    {
        try
        {
            return send ? channel_.GetVpnSendPacketBuffer() : channel_.GetVpnReceivePacketBuffer();
        }
        catch (...)
        {
            // Pool exhausted: hand back what we have, then retry once (FINDINGS c).
            flush();
            return send ? channel_.GetVpnSendPacketBuffer() : channel_.GetVpnReceivePacketBuffer();
        }
    }

    static void fill(const VpnPacketBuffer &pb, const uint8_t *data, size_t len)
    {
        auto b = pb.Buffer();
        if (len > b.Capacity())
            throw std::runtime_error("packet of " + std::to_string(len) + " bytes exceeds buffer capacity " + std::to_string(b.Capacity()));
        std::memcpy(b.data(), data, len);
        b.Length(static_cast<uint32_t>(len));
    }

    VpnChannel channel_;
    const bool tcp_;
    const bool server_routing_; // <Routing>server</Routing>: follow the server's redirect-gateway
    DatagramSocket udp_socket_{nullptr};
    StreamSocket tcp_socket_{nullptr};
    event_token msg_token_{};
    std::string server_ip_;
    std::thread tcp_reader_;
    std::atomic<bool> started_{false};
    std::atomic<bool> closing_{false};
    std::optional<TunSettings> active_;
    std::atomic<bool> drop_ipv6_{false};
    int pending_send_ = 0; // engine thread only
    int pending_recv_ = 0;
};

} // namespace

// --------------------------------------------------------------------------- IVpnPlugIn

struct VpnPlugin : implements<VpnPlugin, IVpnPlugIn>
{
    void Connect(VpnChannel const &channel)
    {
        diag::log("=== Connect");
        const auto t0 = std::chrono::steady_clock::now();
        std::shared_ptr<Connection> conn;
        bool installed = false;
        bool platform_reconnect = false;
        try
        {
            // Idempotent: the platform retries Connect in bursts; replace any leftover session.
            if (auto old = take())
            {
                diag::log("Connect: replacing previous connection");
                old->shutdown();
            }

            const auto cfg = channel.Configuration();
            const std::string custom = narrow(cfg.CustomField().c_str());
            platform_reconnect = custom.find("RECONNECT</ConnectionType>") != std::string::npos;
            if (const auto p = custom.find("<ConnectionDetails>"); p != std::string::npos)
                diag::log("platform: " + custom.substr(p, custom.find("</ConnectionDetails>", p) + 20 - p));
            const auto ex = config::extract(custom);
            if (ex.state == config::State::Missing)
                throw ConnectFailure{"This VPN profile has no OpenVPN configuration yet. Import an .ovpn file for it in the "
                                     "VPN Plugin for OpenVPN app."};
            if (ex.state == config::State::Invalid)
                throw ConnectFailure{"This VPN profile's configuration is not valid (" + ex.error + "). Import the .ovpn file again."};

            const ProfileInfo info = evaluate_profile(ex.profile);
            if (!info.ok)
                throw ConnectFailure{"The OpenVPN profile is not valid: " + info.error};

            SessionConfig sc;
            sc.profile = ex.profile;
            sc.connect_timeout_s = static_cast<int>(kConnectDeadline.count());
            if (info.needs_credentials)
            {
                diag::log("requesting username and password");
                const auto asked = std::chrono::steady_clock::now();
                auto creds = channel.RequestCredentialsAsync(VpnCredentialType::UsernamePassword).get();
                auto pc = creds ? creds.PasskeyCredential() : nullptr;
                if (!pc)
                {
                    // The platform gives up after 5 minutes but leaves the dialog on screen
                    // (docs/FINDINGS.md, Phase 4); what is typed into it afterwards is lost.
                    if (std::chrono::steady_clock::now() - asked > std::chrono::minutes(4))
                        throw ConnectFailure{"The username and password prompt timed out. Close it and connect again."};
                    throw ConnectFailure{"No username and password were entered."};
                }
                pc.RetrievePassword();
                sc.username = narrow(pc.UserName().c_str());
                sc.password = narrow(pc.Password().c_str());
                // Never log the password itself.
                diag::log("credentials received after " +
                          std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - asked).count()) +
                          " ms: username " + (sc.username.empty() ? std::string("empty") : "'" + sc.username + "'") + ", password " +
                          std::to_string(sc.password.size()) + " chars, resource '" + narrow(pc.Resource().c_str()) + "'");
            }

            const auto hosts = cfg.ServerHostNameList();
            if (!hosts || hosts.Size() == 0)
                throw ConnectFailure{"This VPN profile has no server address."};

            // One transport per Connect: ReplaceAndAssociateTransport and a second
            // AddAndAssociateTransport both fail before Start (E_INVALIDARG), so a broken TCP
            // stream can't be retried inside Connect (FINDINGS, Phase 2). openvpn3 retries UDP
            // by itself over the same socket.
            if (platform_reconnect && info.proto == Proto::Tcp)
            {
                // The platform reconnects ~0.5 s after the stream breaks, often before a
                // restarting server accepts again, and it doesn't retry a failed reconnect.
                diag::log("platform reconnect over TCP: waiting " + std::to_string(kTcpReconnectDelay.count()) + " s first");
                std::this_thread::sleep_for(kTcpReconnectDelay);
            }
            diag::log(std::string("routing mode: ") + (ex.server_routing ? "server default" : "profile split-tunneling setting"));
            conn = std::make_shared<Connection>(channel, info.proto == Proto::Tcp, ex.server_routing);
            conn->session = std::make_unique<Session>(*conn, sc);
            conn->open(hosts.GetAt(0), info.remote_port);
            put(conn);
            installed = true;
            conn->session->start();
            if (conn->tcp())
                conn->start_tcp_reader();
            const std::string err = conn->session->wait_connected(kConnectDeadline + std::chrono::seconds(5));
            if (!err.empty())
                throw ConnectFailure{friendly_error(err)};

            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            diag::log("=== connected in " + std::to_string(ms) + " ms");
            diag::write_status(true, "", conn->notes);
        }
        catch (...)
        {
            const std::string msg = describe_current_exception();
            // If a newer Connect already replaced this attempt, its outcome is the one to report.
            const bool superseded = installed && !remove(conn);
            if (conn)
                conn->shutdown();
            if (superseded)
            {
                diag::log("=== superseded Connect ended: " + msg);
                return;
            }
            diag::log("=== Connect failed: " + msg);
            diag::write_status(false, msg);
            guarded("SetErrorMessage", [&] { channel.SetErrorMessage(widen(msg)); });
        }
    }

    void Disconnect(VpnChannel const &channel)
    {
        diag::log("=== Disconnect");
        guarded("Disconnect", [&] {
            if (auto c = take())
                c->shutdown();
            channel.Stop();
        });
    }

    void GetKeepAlivePayload(VpnChannel const &, VpnPacketBuffer &keepAlivePacket)
    {
        // openvpn3 sends its own pings; the platform rarely calls this anyway (FINDINGS d).
        keepAlivePacket = nullptr;
    }

    void Encapsulate(VpnChannel const &, VpnPacketBufferList const &packets, VpnPacketBufferList const &)
    {
        guarded("Encapsulate", [&] {
            auto c = current();
            std::vector<VpnPacketBuffer> consumed;
            while (packets.Size() > 0)
            {
                auto p = packets.RemoveAtBegin();
                if (c && c->session)
                {
                    auto b = p.Buffer();
                    if (c->accept_os_packet(b.data(), b.Length()))
                        c->session->on_packet_from_os(b.data(), b.Length());
                }
                consumed.push_back(p);
            }
            // Returning the buffers to the input list gives them back to the pool (FINDINGS c).
            for (auto &p : consumed)
                packets.Append(p);
        });
    }

    void Decapsulate(VpnChannel const &, VpnPacketBuffer const &encapBuffer, VpnPacketBufferList const &, VpnPacketBufferList const &)
    {
        guarded("Decapsulate", [&] {
            if (auto c = current(); c && c->session)
            {
                auto b = encapBuffer.Buffer();
                c->session->on_server_bytes(b.data(), b.Length());
            }
        });
    }

  private:
    std::shared_ptr<Connection> current()
    {
        std::lock_guard lk(m_);
        return conn_;
    }
    std::shared_ptr<Connection> take()
    {
        std::lock_guard lk(m_);
        return std::exchange(conn_, nullptr);
    }
    // Returns false if c was no longer the current connection.
    bool remove(const std::shared_ptr<Connection> &c)
    {
        std::lock_guard lk(m_);
        if (conn_ != c)
            return false;
        conn_.reset();
        return true;
    }
    void put(std::shared_ptr<Connection> c)
    {
        std::lock_guard lk(m_);
        conn_ = std::move(c);
    }

    std::mutex m_;
    std::shared_ptr<Connection> conn_;
};

IVpnPlugIn make_plugin()
{
    return make<VpnPlugin>();
}

} // namespace ovpn::plugin
