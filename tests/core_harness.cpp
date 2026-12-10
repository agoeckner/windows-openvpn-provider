// core_harness: runs an ovpn::Session against a real OpenVPN server over Winsock, with no
// WinRT and no VPN platform. The "tunnel" is simulated: the harness crafts ICMP echo requests
// from the assigned tunnel address and checks the echo replies that come back decrypted.
//
// Usage:
//   core_harness <profile.ovpn> [--user U --pass P] [--seconds N] [--ping IP]... [--quiet]
//
// Exit code 0 when the session connects and at least 90% of pings to every target are answered.

#include "session.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
const auto t0 = Clock::now();
std::mutex out_m;
bool quiet = false;
bool trace = false;

void say(const std::string &s, bool always = true)
{
    if (!always && quiet)
        return;
    std::lock_guard lk(out_m);
    const double t = std::chrono::duration<double>(Clock::now() - t0).count();
    std::fprintf(stderr, "[%8.3f] %s\n", t, s.c_str());
}

uint16_t checksum(const uint8_t *p, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        s += (p[i] << 8) | p[i + 1];
    if (n & 1)
        s += p[n - 1] << 8;
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return static_cast<uint16_t>(~s);
}

std::vector<uint8_t> icmp_echo(uint32_t src, uint32_t dst, uint16_t id, uint16_t seq)
{
    std::vector<uint8_t> p(20 + 8 + 32);
    p[0] = 0x45;
    p[2] = static_cast<uint8_t>(p.size() >> 8);
    p[3] = static_cast<uint8_t>(p.size());
    p[8] = 64; // TTL
    p[9] = 1;  // ICMP
    std::memcpy(&p[12], &src, 4);
    std::memcpy(&p[16], &dst, 4);
    const uint16_t ipc = checksum(p.data(), 20);
    p[10] = static_cast<uint8_t>(ipc >> 8);
    p[11] = static_cast<uint8_t>(ipc);
    uint8_t *ic = &p[20];
    ic[0] = 8; // echo request
    ic[4] = static_cast<uint8_t>(id >> 8);
    ic[5] = static_cast<uint8_t>(id);
    ic[6] = static_cast<uint8_t>(seq >> 8);
    ic[7] = static_cast<uint8_t>(seq);
    for (int i = 0; i < 32; ++i)
        ic[8 + i] = static_cast<uint8_t>('a' + i % 26);
    const uint16_t icc = checksum(ic, 8 + 32);
    ic[2] = static_cast<uint8_t>(icc >> 8);
    ic[3] = static_cast<uint8_t>(icc);
    return p;
}

std::string ip_str(uint32_t a)
{
    char b[INET_ADDRSTRLEN];
    in_addr in{};
    in.s_addr = a;
    inet_ntop(AF_INET, &in, b, sizeof b);
    return b;
}

class WinsockPort : public ovpn::ChannelPort
{
  public:
    WinsockPort(SOCKET s, std::string server, bool tcp)
        : sock_(s), server_(std::move(server)), tcp_(tcp)
    {
    }

    std::string server_address() override
    {
        return server_;
    }

    void send_to_server(const uint8_t *data, size_t len) override
    {
        size_t off = 0;
        while (off < len)
        {
            const int n = send(sock_, reinterpret_cast<const char *>(data + off), static_cast<int>(len - off), 0);
            if (n == SOCKET_ERROR)
                throw std::runtime_error("send failed: " + std::to_string(WSAGetLastError()));
            off += n;
            if (!tcp_)
                break;
        }
        sent_frames++;
        if (trace)
            say("sent " + std::to_string(len) + " bytes, opcode " + std::to_string(data[tcp_ ? 2 : 0] >> 3));
    }

    void inject_packet(const uint8_t *p, size_t len) override
    {
        injected++;
        if (len >= 28 && (p[0] >> 4) == 4 && p[9] == 1)
        {
            const size_t ihl = (p[0] & 15) * 4;
            if (len >= ihl + 8 && p[ihl] == 0)
            {
                uint32_t src;
                std::memcpy(&src, p + 12, 4);
                const uint16_t seq = (p[ihl + 6] << 8) | p[ihl + 7];
                std::lock_guard lk(m_);
                auto it = pending_.find({src, seq});
                if (it != pending_.end())
                {
                    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - it->second).count();
                    auto &st = stats_[src];
                    st.received++;
                    st.rtt_sum += ms;
                    if (ms > st.rtt_max)
                        st.rtt_max = ms;
                    pending_.erase(it);
                }
            }
        }
    }

    void flush() override
    {
        flushes++;
    }

    void start_tunnel(const ovpn::TunSettings &s) override
    {
        say("start_tunnel: ipv4=" + s.ipv4 + "/" + std::to_string(s.ipv4_prefix) + " ipv6=" + s.ipv6 + " mtu=" + std::to_string(s.mtu) +
            " server=" + s.server_address + " redirect_gw4=" + std::to_string(s.redirect_gateway_ipv4));
        for (const auto &r : s.include_routes)
            say("  include " + r.address + "/" + std::to_string(r.prefix));
        for (const auto &r : s.exclude_routes)
            say("  exclude " + r.address + "/" + std::to_string(r.prefix));
        for (const auto &d : s.dns_servers)
            say("  dns " + d);
        for (const auto &d : s.split_dns_domains)
            say("  split-dns domain " + d);
        for (const auto &d : s.search_domains)
            say("  search domain " + d);
        if (!s.ipv4.empty())
            inet_pton(AF_INET, s.ipv4.c_str(), &tunnel_ip_);
        tunnel_starts++;
    }

    void log(const std::string &line) override
    {
        say("ovpn: " + line, false);
    }

    void on_event(const std::string &name, const std::string &info, bool error, bool fatal) override
    {
        say("EVENT " + name + (info.empty() ? "" : " (" + info + ")") + (fatal ? " [fatal]" : error ? " [error]" : ""));
        if (name == "RECONNECTING")
            reconnects++;
    }

    void sent_ping(uint32_t dst, uint16_t seq)
    {
        std::lock_guard lk(m_);
        pending_[{dst, seq}] = Clock::now();
        stats_[dst].sent++;
    }

    struct PingStats
    {
        int sent = 0, received = 0;
        double rtt_sum = 0, rtt_max = 0;
    };
    std::map<uint32_t, PingStats> ping_stats()
    {
        std::lock_guard lk(m_);
        return stats_;
    }

    uint32_t tunnel_ip_ = 0;
    std::atomic<uint64_t> sent_frames{0}, injected{0}, flushes{0}, tunnel_starts{0}, reconnects{0};

  private:
    SOCKET sock_;
    std::string server_;
    bool tcp_;
    std::mutex m_;
    std::map<std::pair<uint32_t, uint16_t>, Clock::time_point> pending_;
    std::map<uint32_t, PingStats> stats_;
};

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: core_harness <profile.ovpn> [--user U --pass P] [--seconds N] [--ping IP]... [--server ADDR] [--trace] [--quiet]\n");
        return 2;
    }
    std::string profile_path = argv[1], user, pass, server_override;
    int seconds = 10;
    std::vector<std::string> targets;
    for (int i = 2; i < argc; ++i)
    {
        std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--user") user = next();
        else if (a == "--pass") pass = next();
        else if (a == "--seconds") seconds = std::stoi(next());
        else if (a == "--ping") targets.push_back(next());
        else if (a == "--quiet") quiet = true;
        else if (a == "--server") server_override = next(); // IPv4 or IPv6 literal/host instead of the profile's
        else if (a == "--trace") trace = true;                // log every datagram's size
    }

    std::ifstream f(profile_path, std::ios::binary);
    if (!f)
    {
        say("cannot read " + profile_path);
        return 2;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string profile = ss.str();

    const auto info = ovpn::evaluate_profile(profile);
    say("profile: ok=" + std::to_string(info.ok) + " remote=" + info.remote_host + ":" + info.remote_port + " proto=" +
        (info.proto == ovpn::Proto::Tcp ? "tcp" : "udp") + " needs_credentials=" + std::to_string(info.needs_credentials) +
        (info.error.empty() ? "" : " error=" + info.error));
    if (!info.ok)
        return 1;
    const bool tcp = info.proto == ovpn::Proto::Tcp;

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = server_override.empty() ? AF_INET : AF_UNSPEC;
    hints.ai_socktype = tcp ? SOCK_STREAM : SOCK_DGRAM;
    const std::string host = server_override.empty() ? info.remote_host : server_override;
    if (getaddrinfo(host.c_str(), info.remote_port.c_str(), &hints, &res) != 0 || !res)
    {
        say("cannot resolve " + info.remote_host);
        return 1;
    }
    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) != 0)
    {
        say("connect failed: " + std::to_string(WSAGetLastError()));
        return 1;
    }
    if (tcp)
    {
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof nodelay);
    }
    char server_ip[INET6_ADDRSTRLEN] = {};
    getnameinfo(res->ai_addr, static_cast<socklen_t>(res->ai_addrlen), server_ip, sizeof server_ip, nullptr, 0, NI_NUMERICHOST);
    freeaddrinfo(res);
    say(std::string("socket connected to ") + server_ip + (tcp ? " (tcp)" : " (udp)"));

    WinsockPort port(s, server_ip, tcp);
    ovpn::SessionConfig cfg;
    cfg.profile = profile;
    cfg.username = user;
    cfg.password = pass;
    ovpn::Session session(port, cfg);

    std::atomic<bool> reading{true};
    std::thread reader([&] {
        std::vector<uint8_t> buf(65536);
        while (reading)
        {
            const int n = recv(s, reinterpret_cast<char *>(buf.data()), static_cast<int>(buf.size()), 0);
            if (n <= 0)
            {
                if (reading)
                    say("socket closed/recv error: " + std::to_string(n <= 0 ? WSAGetLastError() : 0));
                break;
            }
            if (trace)
                say("recv " + std::to_string(n) + " bytes, opcode " + std::to_string(buf[tcp ? 2 : 0] >> 3));
            session.on_server_bytes(buf.data(), n);
        }
    });

    session.start();
    const auto t_connect = Clock::now();
    const std::string err = session.wait_connected(std::chrono::seconds(70));
    const double connect_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_connect).count();
    int rc = 0;
    if (!err.empty())
    {
        say("CONNECT FAILED after " + std::to_string(static_cast<int>(connect_ms)) + "ms: " + err);
        rc = 1;
    }
    else
    {
        say("CONNECTED in " + std::to_string(static_cast<int>(connect_ms)) + "ms, tunnel ip " + ip_str(port.tunnel_ip_));
        std::vector<uint32_t> dsts;
        for (const auto &t : targets)
        {
            uint32_t a = 0;
            inet_pton(AF_INET, t.c_str(), &a);
            dsts.push_back(a);
        }
        for (int sec = 0; sec < seconds && !session.ended(); ++sec)
        {
            for (auto d : dsts)
            {
                auto pkt = icmp_echo(port.tunnel_ip_, d, 0x4242, static_cast<uint16_t>(sec));
                port.sent_ping(d, static_cast<uint16_t>(sec));
                session.on_packet_from_os(pkt.data(), pkt.size());
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (session.ended())
        {
            say("SESSION ENDED EARLY: " + session.end_reason());
            rc = 1;
        }
        for (const auto &[dst, st] : port.ping_stats())
        {
            char line[160];
            std::snprintf(line, sizeof line, "ping %s: %d/%d replies, avg %.1f ms, max %.1f ms", ip_str(dst).c_str(), st.received, st.sent,
                          st.received ? st.rtt_sum / st.received : 0.0, st.rtt_max);
            say(line);
            if (st.received * 10 < st.sent * 9)
                rc = 1;
        }
    }
    const auto st = session.stats();
    say("frames sent=" + std::to_string(port.sent_frames) + " injected=" + std::to_string(port.injected) + " flushes=" +
        std::to_string(port.flushes) + " batches=" + std::to_string(st.batches) + " dropped=" + std::to_string(st.dropped_input) +
        " tunnel_starts=" + std::to_string(port.tunnel_starts) + " reconnects=" + std::to_string(port.reconnects));

    say("core counters: " + session.core_counters());
    session.stop();
    reading = false;
    closesocket(s);
    reader.join();
    say(rc == 0 ? "RESULT: PASS" : "RESULT: FAIL");
    return rc;
}
