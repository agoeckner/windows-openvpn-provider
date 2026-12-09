// ovpn_core: an OpenVPN client session (openvpn3) whose tunnel and transport are provided
// by the host through ChannelPort. No openvpn3 or WinRT types appear in this header, so the
// WinRT plug-in and the Winsock test harness share it.
//
// Threading model (see docs/FINDINGS.md):
//  * The session runs openvpn3's event loop on its own "engine" thread.
//  * Input from any thread (on_server_bytes, on_packet_from_os) is queued and processed on the
//    engine thread in batches; ChannelPort::flush() is called after each batch.
//  * Every ChannelPort method is called on the engine thread.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ovpn {

enum class Proto
{
    Udp,
    Tcp
};

struct Route
{
    std::string address;
    int prefix = 0;
    bool ipv6 = false;
};

// Tunnel settings negotiated with the server (pushed + local options).
struct TunSettings
{
    std::string ipv4; // empty if none
    int ipv4_prefix = 0;
    std::string ipv6; // empty if none
    int ipv6_prefix = 0;
    std::vector<Route> include_routes;
    std::vector<Route> exclude_routes;
    // The server asked for redirect-gateway. Informational only: the Windows profile's
    // SplitTunneling flag decides routing, never this (see docs/FINDINGS.md, g).
    bool redirect_gateway_ipv4 = false;
    bool redirect_gateway_ipv6 = false;
    std::vector<std::string> dns_servers;
    std::vector<std::string> split_dns_domains; // resolve only these names through the tunnel DNS
    std::vector<std::string> search_domains;
    int mtu = 0;                // 0 = not specified
    std::string server_address; // the VPN server's IP as used by the transport
    std::string summary;        // human-readable dump for logs
};

struct ProfileInfo
{
    bool ok = false;
    std::string error;
    std::string remote_host;
    std::string remote_port;
    Proto proto = Proto::Udp;
    bool needs_credentials = false; // auth-user-pass
    std::string userlocked_username;
    std::string profile_name;
};

// Parses and validates an .ovpn profile without connecting.
ProfileInfo evaluate_profile(const std::string &ovpn);

class ChannelPort
{
  public:
    virtual ~ChannelPort() = default;

    // Called once on the engine thread before anything else (e.g. to join the COM MTA).
    virtual void engine_thread_init() {}

    // Address of the server the transport is connected to (IP literal).
    virtual std::string server_address() = 0;

    // Bytes for the server, already framed for the transport (2-byte length prefix for TCP).
    virtual void send_to_server(const uint8_t *data, size_t len) = 0;

    // A decrypted IP packet for the local network stack.
    virtual void inject_packet(const uint8_t *data, size_t len) = 0;

    // End of a batch of send_to_server / inject_packet calls.
    virtual void flush() = 0;

    // Create the tunnel interface. May block (VpnChannel.Start). Throw to fail the session.
    // Called again on reconnect; the port decides whether changed settings are acceptable.
    virtual void start_tunnel(const TunSettings &settings) = 0;

    virtual void log(const std::string &line) = 0;

    // openvpn3 events (CONNECTED, RECONNECTING, AUTH_FAILED, ...).
    virtual void on_event(const std::string &name, const std::string &info, bool error, bool fatal) {}
};

struct SessionConfig
{
    std::string profile; // .ovpn content
    std::string username;
    std::string password;
    int connect_timeout_s = 60;
    size_t queue_cap = 4096; // per-session input queue limit; excess is dropped
};

class Session
{
  public:
    Session(ChannelPort &port, SessionConfig config);
    ~Session(); // stops the session and joins the engine thread
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    // Starts the engine thread. Call once.
    void start();

    // Blocks until the tunnel is connected (returns ""), the session fails (returns the
    // reason) or the timeout expires (stops the session, returns a timeout message).
    std::string wait_connected(std::chrono::milliseconds timeout);

    // Input. Thread-safe.
    void on_server_bytes(const uint8_t *data, size_t len);
    // As on_server_bytes, but returns only after the engine has processed the bytes.
    // Used for pre-Start TCP reads (see tunnel_starting()).
    void on_server_bytes_sync(const uint8_t *data, size_t len);
    void on_packet_from_os(const uint8_t *data, size_t len);

    // True once openvpn3 has begun tunnel setup (PUSH_REPLY processed). A pre-Start reader
    // must not issue further socket reads after this.
    bool tunnel_starting() const;

    // True after the session has ended (stopped, failed or disconnected).
    bool ended() const;
    std::string end_reason() const;

    struct Stats
    {
        uint64_t dropped_input = 0;
        uint64_t batches = 0;
    };
    Stats stats() const;

    // Non-zero openvpn3 session counters ("NAME=value ..."), for diagnostics. Thread-safe.
    std::string core_counters() const;

    // Thread-safe; idempotent. Does not join (the destructor does).
    void stop();

    // Ends the session with a reason (reported by wait_connected / end_reason). Thread-safe;
    // may be called from ChannelPort callbacks on the engine thread.
    void abort(const std::string &reason);

    struct Impl;

  private:
    std::unique_ptr<Impl> impl_;
};

} // namespace ovpn
