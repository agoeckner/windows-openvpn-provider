// ovpn_core implementation: openvpn3 ClientAPI with an external tun and an external transport
// that both go through ChannelPort. See session.hpp for the threading model.

#include "session.hpp"

// openvpn3 logging: with OPENVPN_EXTERNAL_TUN_FACTORY, ovpncli.hpp pulls in headers that use
// the log macros before ovpncli.cpp sets up its own thread log, so use openvpn3's LogBase
// mechanism instead (as its test/ovpncli/cli.cpp does). The log context is thread-local and is
// installed on the engine thread (SessionLog below).
#include <openvpn/log/logbase.hpp>
#include <client/ovpncli.cpp>

#include <openvpn/tun/builder/capture.hpp>

#include <atomic>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

namespace ovpn {
using namespace openvpn;

namespace {

// The port is host code (WinRT in the plug-in) and may throw types that aren't std::exception,
// such as winrt::hresult_error. Nothing may unwind through openvpn3 or out of the engine
// thread (that would std::terminate the host), so every boundary catches (...) and uses this.
std::string current_exception_text()
{
    try
    {
        throw;
    }
    catch (const std::exception &ex)
    {
        return ex.what();
    }
    catch (...)
    {
        return "non-standard exception from the host";
    }
}

// True if the profile has the directive `name` as a line ("name ...") or an inline block (<name>).
bool has_directive(const std::string &profile, const std::string &name)
{
    size_t pos = 0;
    while (pos < profile.size())
    {
        size_t end = profile.find('\n', pos);
        if (end == std::string::npos)
            end = profile.size();
        size_t b = profile.find_first_not_of(" \t", pos);
        if (b < end)
        {
            const std::string line = profile.substr(b, end - b);
            if (line.compare(0, name.size() + 2, "<" + name + ">") == 0)
                return true;
            if (line.compare(0, name.size(), name) == 0
                && (line.size() == name.size() || std::isspace(static_cast<unsigned char>(line[name.size()]))))
                return true;
        }
        pos = end + 1;
    }
    return false;
}

// openvpn3 treats a profile without both `cert` and `key` as External PKI (the key lives in a
// store the app provides) unless it says `setenv CLIENT_CERT 0`. This plug-in has no key store.
// OpenVPN 2 instead connects without a client certificate when the profile has neither and uses
// auth-user-pass (servers with `verify-client-cert none`), so do the same.
// Returns "" when the profile can be used (setting disable_client_cert when needed), else why not.
std::string client_cert_policy(const std::string &profile, const ClientAPI::EvalConfig &ev, bool &disable_client_cert)
{
    disable_client_cert = false;
    if (!ev.externalPki)
        return "";
    if (has_directive(profile, "pkcs12"))
        return "PKCS#12 client certificates (pkcs12) aren't supported. Use inline <cert> and <key> blocks.";
    if (has_directive(profile, "cryptoapicert"))
        return "Certificates from the Windows certificate store (cryptoapicert) aren't supported. Use inline <cert> and <key> blocks.";
    if (has_directive(profile, "management-external-key") || profile.find("EXTERNAL_PKI") != std::string::npos)
        return "Profiles with an external private key aren't supported. Use inline <cert> and <key> blocks.";
    const bool cert = has_directive(profile, "cert"), key = has_directive(profile, "key");
    if (cert != key)
        return cert ? "The profile has a client certificate (cert) but no private key (key)."
                    : "The profile has a private key (key) but no client certificate (cert).";
    if (ev.autologin)
        return "The profile has no client certificate and no auth-user-pass, so it has no way to sign in.";
    disable_client_cert = true; // username/password only
    return "";
}

} // namespace

namespace {
class WrtTransport;
class WrtTun;
class SessionClient;
} // namespace

struct Session::Impl
{
    Impl(ChannelPort &p, SessionConfig c);
    ~Impl();

    ChannelPort &port;
    SessionConfig cfg;
    std::unique_ptr<SessionClient> client;
    std::thread thread;

    // Session state, guarded by m.
    enum class State
    {
        Idle,
        Connecting,
        Connected,
        Ended
    };
    mutable std::mutex m;
    std::condition_variable cv;
    State state = State::Idle;
    std::string fatal_reason; // first fatal event
    std::string end_reason;

    std::atomic<bool> tunnel_starting{false};
    std::atomic<bool> stop_requested{false};

    // Engine-thread-only state. The objects are owned by openvpn3 (refcounted); these raw
    // pointers are cleared by the objects themselves when they stop or are destroyed.
    WrtTransport *transport = nullptr;
    WrtTun *tun = nullptr;
    bool in_batch = false;

    // Input queue, guarded by qm.
    struct Item
    {
        bool from_server;
        std::vector<uint8_t> data;
        std::promise<void> *done;
    };
    std::mutex qm;
    std::deque<Item> queue;
    openvpn_io::io_context *ioc = nullptr;
    bool closed = false;
    bool drain_posted = false;
    std::atomic<uint64_t> dropped{0};
    std::atomic<uint64_t> batches{0};

    void run();
    void finish(const std::string &reason);
    void enqueue(bool from_server, const uint8_t *data, size_t len, std::promise<void> *done);
    void attach_ioc(openvpn_io::io_context &io);
    void drain();

    // Called after send_to_server / inject_packet outside a batch (e.g. timer-driven pings).
    void after_output()
    {
        if (!in_batch)
            port.flush();
    }

    void log(const std::string &s)
    {
        try
        {
            port.log(s);
        }
        catch (...)
        {
        }
    }
};

namespace {

// ------------------------------------------------------------------------- transport

class WrtTransport : public TransportClient
{
  public:
    using Ptr = RCPtr<WrtTransport>;

    WrtTransport(Session::Impl &s, openvpn_io::io_context &io, TransportClientParent *parent, const ExternalTransport::Config &conf)
        : s_(s), io_(io), parent_(parent), conf_(conf), tcp_(conf.protocol.is_tcp())
    {
    }

    ~WrtTransport() override
    {
        detach();
    }

    void transport_start() override
    {
        try
        {
            server_addr_ = IP::Addr::from_string(s_.port.server_address());
        }
        catch (...)
        {
            parent_->transport_error(openvpn::Error::TRANSPORT_ERROR, "no server address: " + current_exception_text());
            return;
        }
        s_.transport = this;
        s_.attach_ioc(io_);
        parent_->transport_wait();
        // The socket is already connected by the host; tell the protocol asynchronously, as
        // openvpn3's own transports do from their connect completion handler.
        openvpn_io::post(io_, [self = Ptr(this)] {
            if (!self->halt_)
                self->parent_->transport_connecting();
        });
    }

    // Bytes from the server (UDP: one datagram; TCP: any chunk of the stream).
    void deliver(const std::vector<uint8_t> &d)
    {
        if (halt_)
            return;
        conf_.stats->inc_stat(SessionStats::BYTES_IN, d.size());
        if (!tcp_)
        {
            deliver_packet(d.data(), d.size(), Frame::READ_LINK_UDP);
            return;
        }
        // TCP: reassemble [2-byte big-endian length][packet] frames from arbitrary chunks.
        rx_.insert(rx_.end(), d.begin(), d.end());
        size_t off = 0;
        while (!halt_ && rx_.size() - off >= 2)
        {
            const size_t n = (static_cast<size_t>(rx_[off]) << 8) | rx_[off + 1];
            if (n == 0)
            {
                halt_ = true;
                parent_->transport_error(openvpn::Error::TRANSPORT_ERROR, "TCP framing error: zero-length packet");
                return;
            }
            if (rx_.size() - off - 2 < n)
                break;
            deliver_packet(rx_.data() + off + 2, n, Frame::READ_LINK_TCP);
            off += 2 + n;
        }
        rx_.erase(rx_.begin(), rx_.begin() + static_cast<std::ptrdiff_t>(off));
    }

    bool transport_send_const(const Buffer &buf) override
    {
        return send(buf.c_data(), buf.size());
    }
    bool transport_send(BufferAllocated &buf) override
    {
        return send(buf.c_data(), buf.size());
    }
    bool transport_send_queue_empty() override
    {
        return true;
    }
    bool transport_has_send_queue() override
    {
        return false;
    }
    void transport_stop_requeueing() override
    {
    }
    size_t transport_send_queue_size() override
    {
        return 0;
    }
    void reset_align_adjust(const size_t) override
    {
    }
    IP::Addr server_endpoint_addr() const override
    {
        return server_addr_;
    }
    void server_endpoint_info(std::string &host, std::string &port, std::string &proto, std::string &ip_addr) const override
    {
        host = server_addr_.to_string();
        port.clear();
        proto = conf_.protocol.str();
        ip_addr = host;
    }
    Protocol transport_protocol() const override
    {
        return conf_.protocol;
    }
    void stop() override
    {
        halt_ = true;
        detach();
    }
    void transport_reparent(TransportClientParent *parent) override
    {
        parent_ = parent;
    }

  private:
    // One complete OpenVPN packet, in a buffer laid out the way openvpn3 expects.
    void deliver_packet(const uint8_t *data, size_t len, unsigned int ctx)
    {
        conf_.stats->inc_stat(SessionStats::PACKETS_IN, 1);
        BufferAllocated buf;
        (*conf_.frame)[ctx].prepare(buf);
        if (len > buf.remaining())
        {
            conf_.stats->error(openvpn::Error::BUFFER_ERROR);
            return; // larger than any valid packet for this frame: drop
        }
        buf.write(data, len);
        parent_->transport_recv(buf);
    }

    bool send(const uint8_t *data, size_t len)
    {
        if (halt_)
            return false;
        try
        {
            if (tcp_)
            {
                if (len > 0xffff)
                    return false;
                framed_.resize(len + 2);
                framed_[0] = static_cast<uint8_t>(len >> 8);
                framed_[1] = static_cast<uint8_t>(len & 0xff);
                std::memcpy(framed_.data() + 2, data, len);
                s_.port.send_to_server(framed_.data(), framed_.size());
            }
            else
                s_.port.send_to_server(data, len);
            conf_.stats->inc_stat(SessionStats::BYTES_OUT, len);
            conf_.stats->inc_stat(SessionStats::PACKETS_OUT, 1);
            s_.after_output();
            return true;
        }
        catch (...)
        {
            s_.log(std::string("send to server failed: ") + current_exception_text());
            return false;
        }
    }

    void detach()
    {
        if (s_.transport == this)
            s_.transport = nullptr;
    }

    Session::Impl &s_;
    openvpn_io::io_context &io_;
    TransportClientParent *parent_;
    ExternalTransport::Config conf_;
    const bool tcp_;
    bool halt_ = false;
    IP::Addr server_addr_;
    std::vector<uint8_t> rx_; // TCP reassembly
    std::vector<uint8_t> framed_;
};

class WrtTransportFactory : public TransportClientFactory
{
  public:
    WrtTransportFactory(Session::Impl &s, const ExternalTransport::Config &conf)
        : s_(s), conf_(conf)
    {
    }
    TransportClient::Ptr new_transport_client_obj(openvpn_io::io_context &io, TransportClientParent *parent) override
    {
        return new WrtTransport(s_, io, parent, conf_);
    }

  private:
    Session::Impl &s_;
    ExternalTransport::Config conf_;
};

// ------------------------------------------------------------------------- tun

TunSettings to_settings(const TunBuilderCapture &c, const IP::Addr &server)
{
    TunSettings t;
    if (const auto *a = c.vpn_ipv4())
    {
        t.ipv4 = a->address;
        t.ipv4_prefix = a->prefix_length;
    }
    if (const auto *a = c.vpn_ipv6())
    {
        t.ipv6 = a->address;
        t.ipv6_prefix = a->prefix_length;
    }
    for (const auto &r : c.add_routes)
        t.include_routes.push_back({r.address, r.prefix_length, r.ipv6});
    for (const auto &r : c.exclude_routes)
        t.exclude_routes.push_back({r.address, r.prefix_length, r.ipv6});
    t.redirect_gateway_ipv4 = c.reroute_gw.ipv4;
    t.redirect_gateway_ipv6 = c.reroute_gw.ipv6;
    for (const auto &[priority, server_cfg] : c.dns_options.servers)
    {
        for (const auto &addr : server_cfg.addresses)
            t.dns_servers.push_back(addr.address);
        for (const auto &d : server_cfg.domains)
            t.split_dns_domains.push_back(d.domain);
    }
    for (const auto &d : c.dns_options.search_domains)
        t.search_domains.push_back(d.domain);
    t.mtu = c.mtu;
    t.server_address = server.to_string();
    t.summary = c.to_string();
    return t;
}

class WrtTun : public TunClient
{
  public:
    WrtTun(Session::Impl &s, TunClientParent &parent, const ExternalTun::Config &conf)
        : s_(s), parent_(parent), conf_(conf)
    {
    }

    ~WrtTun() override
    {
        detach();
    }

    void tun_start(const OptionList &opt, TransportClient &transcli, CryptoDCSettings &) override
    {
        try
        {
            s_.tunnel_starting = true;
            TunBuilderCapture::Ptr cap(new TunBuilderCapture());
            TunProp::State::Ptr state(new TunProp::State());
            const IP::Addr server = transcli.server_endpoint_addr();
            parent_.tun_pre_tun_config();
            TunProp::configure_builder(cap.get(), state.get(), conf_.stats.get(), server, conf_.tun_prop, opt, nullptr, false);
            settings_ = to_settings(*cap, server);
            s_.log("tunnel settings:\n" + settings_.summary);
            s_.port.start_tunnel(settings_); // may block (VpnChannel.Start)
            s_.tun = this;
            parent_.tun_connected();
        }
        catch (...)
        {
            stop();
            parent_.tun_error(openvpn::Error::TUN_SETUP_FAILED, current_exception_text());
        }
    }

    // A packet from the local network stack.
    void deliver(const std::vector<uint8_t> &d)
    {
        if (halt_)
            return;
        BufferAllocated buf;
        (*conf_.frame)[Frame::READ_TUN].prepare(buf);
        if (d.size() > buf.remaining())
            return; // larger than the tunnel MTU allows: drop
        buf.write(d.data(), d.size());
        conf_.stats->inc_stat(SessionStats::TUN_BYTES_IN, d.size());
        conf_.stats->inc_stat(SessionStats::TUN_PACKETS_IN, 1);
        parent_.tun_recv(buf);
    }

    bool tun_send(BufferAllocated &buf) override
    {
        if (halt_)
            return false;
        try
        {
            s_.port.inject_packet(buf.c_data(), buf.size());
            conf_.stats->inc_stat(SessionStats::TUN_BYTES_OUT, buf.size());
            conf_.stats->inc_stat(SessionStats::TUN_PACKETS_OUT, 1);
            s_.after_output();
            return true;
        }
        catch (...)
        {
            s_.log(std::string("inject failed: ") + current_exception_text());
            return false;
        }
    }

    std::string tun_name() const override
    {
        return "VpnChannel";
    }
    std::string vpn_ip4() const override
    {
        return settings_.ipv4;
    }
    std::string vpn_ip6() const override
    {
        return settings_.ipv6;
    }
    int vpn_mtu() const override
    {
        return settings_.mtu;
    }
    void set_disconnect() override
    {
    }
    void stop() override
    {
        halt_ = true;
        detach();
    }

  private:
    void detach()
    {
        if (s_.tun == this)
            s_.tun = nullptr;
    }

    Session::Impl &s_;
    TunClientParent &parent_;
    ExternalTun::Config conf_;
    TunSettings settings_;
    bool halt_ = false;
};

class WrtTunFactory : public TunClientFactory
{
  public:
    WrtTunFactory(Session::Impl &s, const ExternalTun::Config &conf)
        : s_(s), conf_(conf)
    {
    }
    TunClient::Ptr new_tun_client_obj(openvpn_io::io_context &, TunClientParent &parent, TransportClient *) override
    {
        return new WrtTun(s_, parent, conf_);
    }
    bool supports_epoch_data() override
    {
        return true; // data channel crypto runs in userspace here
    }

  private:
    Session::Impl &s_;
    ExternalTun::Config conf_;
};

// ------------------------------------------------------------------------- logging

// Receives openvpn3 core log lines on the thread that installed it (the engine thread).
class SessionLog : public LogBase
{
  public:
    explicit SessionLog(Session::Impl &s)
        : s_(s)
    {
    }
    void log(const std::string &str) override
    {
        std::string t = str;
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r'))
            t.pop_back();
        s_.log(t);
    }

  private:
    Session::Impl &s_;
};

// ------------------------------------------------------------------------- client

class SessionClient : public ClientAPI::OpenVPNClient
{
  public:
    explicit SessionClient(Session::Impl &s)
        : s_(s)
    {
    }

    TunClientFactory *new_tun_factory(const ExternalTun::Config &conf, const OptionList &) override
    {
        return new WrtTunFactory(s_, conf);
    }

    TransportClientFactory *new_transport_factory(const ExternalTransport::Config &conf) override
    {
        return new WrtTransportFactory(s_, conf);
    }

    void event(const ClientAPI::Event &ev) override
    {
        s_.log("event " + ev.name + (ev.info.empty() ? "" : ": " + ev.info));
        try
        {
            s_.port.on_event(ev.name, ev.info, ev.error, ev.fatal);
        }
        catch (...)
        {
        }
        std::lock_guard lk(s_.m);
        if (ev.name == "CONNECTED")
            s_.state = Session::Impl::State::Connected;
        if (ev.fatal && s_.fatal_reason.empty())
            s_.fatal_reason = ev.name + (ev.info.empty() ? "" : ": " + ev.info);
        s_.cv.notify_all();
    }

    void acc_event(const ClientAPI::AppCustomControlMessageEvent &) override
    {
    }

    void log(const ClientAPI::LogInfo &li) override
    {
        std::string t = li.text;
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r'))
            t.pop_back();
        s_.log(t);
    }

    void external_pki_cert_request(ClientAPI::ExternalPKICertRequest &req) override
    {
        req.error = true;
        req.errorText = "external PKI is not supported";
    }

    void external_pki_sign_request(ClientAPI::ExternalPKISignRequest &req) override
    {
        req.error = true;
        req.errorText = "external PKI is not supported";
    }

    bool pause_on_connection_timeout() override
    {
        return false;
    }

  private:
    Session::Impl &s_;
};

} // namespace

// ------------------------------------------------------------------------- Impl

Session::Impl::Impl(ChannelPort &p, SessionConfig c)
    : port(p), cfg(std::move(c)), client(std::make_unique<SessionClient>(*this))
{
}

Session::Impl::~Impl() = default;

void Session::Impl::run()
{
    try
    {
        port.engine_thread_init();
    }
    catch (...)
    {
        log(std::string("engine thread init failed: ") + current_exception_text());
    }

    SessionLog session_log(*this);
    Log::Context log_context(&session_log);

    std::string reason;
    try
    {
        ClientAPI::Config c;
        c.content = cfg.profile;
        c.connTimeout = cfg.connect_timeout_s;
        c.info = true;
        c.guiVersion = "windows-openvpn-provider 0.1";
        c.retryOnAuthFailed = false;
        c.tunPersist = false;
        c.dco = false;
        ClientAPI::EvalConfig ev = client->eval_config(c);
        bool no_client_cert = false;
        std::string cert_problem;
        if (!ev.error)
            cert_problem = client_cert_policy(cfg.profile, ev, no_client_cert);
        if (no_client_cert)
        {
            log("profile has no client certificate: signing in with username and password only");
            c.disableClientCert = true;
            ev = client->eval_config(c); // eval_config stores the config used by connect()
        }
        if (ev.error)
            reason = "Invalid profile: " + ev.message;
        else if (!cert_problem.empty())
            reason = cert_problem;
        else if (!ev.autologin)
        {
            if (cfg.username.empty())
                reason = "This profile needs a username and password.";
            else
            {
                ClientAPI::ProvideCreds pc;
                pc.username = cfg.username;
                pc.password = cfg.password;
                const ClientAPI::Status st = client->provide_creds(pc);
                if (st.error)
                    reason = st.message;
            }
        }
        if (reason.empty() && !stop_requested)
        {
            const ClientAPI::Status st = client->connect();
            if (st.error)
                reason = !st.message.empty() ? st.message : st.status;
        }
    }
    catch (...)
    {
        reason = current_exception_text();
    }
    finish(reason);
}

void Session::Impl::finish(const std::string &reason)
{
    // Close the input queue and release any synchronous waiters.
    {
        std::lock_guard lk(qm);
        ioc = nullptr;
        closed = true;
        for (auto &it : queue)
            if (it.done)
                it.done->set_value();
        queue.clear();
    }
    std::string r;
    {
        std::lock_guard lk(m);
        if (!fatal_reason.empty())
            r = fatal_reason;
        else if (!reason.empty())
            r = reason;
        else
            r = stop_requested ? "stopped" : "disconnected";
        end_reason = r;
        state = State::Ended;
        cv.notify_all();
    }
    log("session ended: " + r);
    try
    {
        port.on_event("SESSION_ENDED", r, !stop_requested, true);
    }
    catch (...)
    {
    }
}

void Session::Impl::enqueue(bool from_server, const uint8_t *data, size_t len, std::promise<void> *done)
{
    std::lock_guard lk(qm);
    if (closed || queue.size() >= cfg.queue_cap)
    {
        if (!closed)
            dropped++;
        if (done)
            done->set_value();
        return;
    }
    queue.push_back({from_server, std::vector<uint8_t>(data, data + len), done});
    if (ioc && !drain_posted)
    {
        drain_posted = true;
        openvpn_io::post(*ioc, [this] { drain(); });
    }
}

void Session::Impl::attach_ioc(openvpn_io::io_context &io)
{
    std::lock_guard lk(qm);
    ioc = &io;
    if (!queue.empty() && !drain_posted)
    {
        drain_posted = true;
        openvpn_io::post(io, [this] { drain(); });
    }
}

void Session::Impl::drain()
{
    std::deque<Item> items;
    {
        std::lock_guard lk(qm);
        items.swap(queue);
        drain_posted = false;
    }
    batches++;
    in_batch = true;
    for (auto &it : items)
    {
        try
        {
            if (!stop_requested)
            {
                if (it.from_server)
                {
                    if (transport)
                        transport->deliver(it.data);
                }
                else if (tun)
                    tun->deliver(it.data);
            }
        }
        catch (...)
        {
            log(std::string("input processing error: ") + current_exception_text());
        }
        if (it.done)
            it.done->set_value();
    }
    in_batch = false;
    try
    {
        port.flush();
    }
    catch (...)
    {
        log(std::string("flush failed: ") + current_exception_text());
    }
    if (stop_requested)
        client->stop();
}

// ------------------------------------------------------------------------- Session

Session::Session(ChannelPort &port, SessionConfig config)
    : impl_(std::make_unique<Impl>(port, std::move(config)))
{
}

Session::~Session()
{
    stop();
    if (impl_->thread.joinable())
        impl_->thread.join();
}

void Session::start()
{
    {
        std::lock_guard lk(impl_->m);
        if (impl_->state != Impl::State::Idle)
            return;
        impl_->state = Impl::State::Connecting;
    }
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
}

std::string Session::wait_connected(std::chrono::milliseconds timeout)
{
    std::unique_lock lk(impl_->m);
    const bool done = impl_->cv.wait_for(lk, timeout, [&] {
        return impl_->state == Impl::State::Connected || impl_->state == Impl::State::Ended || !impl_->fatal_reason.empty();
    });
    if (!done)
    {
        lk.unlock();
        stop();
        return "Timed out connecting to the server.";
    }
    if (impl_->state == Impl::State::Connected && impl_->fatal_reason.empty())
        return "";
    if (!impl_->fatal_reason.empty())
        return impl_->fatal_reason;
    return impl_->end_reason;
}

void Session::on_server_bytes(const uint8_t *data, size_t len)
{
    impl_->enqueue(true, data, len, nullptr);
}

void Session::on_server_bytes_sync(const uint8_t *data, size_t len)
{
    std::promise<void> done;
    auto f = done.get_future();
    impl_->enqueue(true, data, len, &done);
    f.wait();
}

void Session::on_packet_from_os(const uint8_t *data, size_t len)
{
    impl_->enqueue(false, data, len, nullptr);
}

bool Session::tunnel_starting() const
{
    return impl_->tunnel_starting;
}

bool Session::ended() const
{
    std::lock_guard lk(impl_->m);
    return impl_->state == Impl::State::Ended;
}

std::string Session::end_reason() const
{
    std::lock_guard lk(impl_->m);
    return impl_->end_reason;
}

Session::Stats Session::stats() const
{
    return {impl_->dropped.load(), impl_->batches.load()};
}

std::string Session::core_counters() const
{
    std::string r;
    try
    {
        const auto bundle = impl_->client->stats_bundle();
        for (size_t i = 0; i < bundle.size(); ++i)
            if (bundle[i])
                r += ClientAPI::OpenVPNClient::stats_name(static_cast<int>(i)) + "=" + std::to_string(bundle[i]) + " ";
    }
    catch (...)
    {
    }
    return r;
}

void Session::abort(const std::string &reason)
{
    {
        std::lock_guard lk(impl_->m);
        if (impl_->fatal_reason.empty())
            impl_->fatal_reason = reason;
        impl_->cv.notify_all();
    }
    impl_->log("session aborted: " + reason);
    stop();
}

void Session::stop()
{
    impl_->stop_requested = true;
    try
    {
        impl_->client->stop(); // thread-safe in openvpn3; no-op before connect() runs
    }
    catch (...)
    {
    }
    // Wake the engine in case connect() started after the call above.
    std::lock_guard lk(impl_->qm);
    if (impl_->ioc && !impl_->drain_posted)
    {
        impl_->drain_posted = true;
        openvpn_io::post(*impl_->ioc, [impl = impl_.get()] { impl->drain(); });
    }
}

// ------------------------------------------------------------------------- evaluate_profile

ProfileInfo evaluate_profile(const std::string &ovpn)
{
    ProfileInfo r;
    try
    {
        ClientAPI::OpenVPNClientHelper helper;
        ClientAPI::Config c;
        c.content = ovpn;
        const ClientAPI::EvalConfig ev = helper.eval_config(c);
        r.ok = !ev.error;
        r.error = ev.message;
        bool no_client_cert = false;
        if (r.ok)
        {
            const std::string problem = client_cert_policy(ovpn, ev, no_client_cert);
            if (!problem.empty())
            {
                r.ok = false;
                r.error = problem;
            }
        }
        r.remote_host = ev.remoteHost;
        r.remote_port = ev.remotePort;
        r.proto = ev.remoteProto.find("tcp") != std::string::npos ? Proto::Tcp : Proto::Udp;
        r.needs_credentials = !ev.autologin;
        r.userlocked_username = ev.userlockedUsername;
        r.profile_name = ev.profileName;
    }
    catch (...)
    {
        r.ok = false;
        r.error = current_exception_text();
    }
    return r;
}

} // namespace ovpn
