// Phase 0 spike: an instrumented IVpnPlugIn that speaks a toy protocol, used to answer the
// platform questions listed in the plan (pre-Start socket I/O, async Append/Flush, idle
// suspension, credentials, Connect duration, routing). Not production code.
//
// Toy protocol. UDP: one frame per datagram. TCP: 2-byte big-endian length prefix.
// Frame = 1 type byte + payload:
//   'H' hello (client -> server)          'C' config "10.99.0.2" (server -> client)
//   'D' IP packet (both directions)       'K' keepalive (both directions)
//   'B' burst marker, payload = decimal sequence number (server -> client)

#include <windows.h>
#include <roapi.h>
#include <winstring.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.Background.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Networking.h>
#include <winrt/Windows.Networking.Sockets.h>
#include <winrt/Windows.Networking.Vpn.h>
#include <winrt/Windows.Security.Credentials.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace winrt;
using namespace winrt::Windows::ApplicationModel::Background;
using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Foundation::Collections;
using namespace winrt::Windows::Networking;
using namespace winrt::Windows::Networking::Sockets;
using namespace winrt::Windows::Networking::Vpn;
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Streams;

using Bytes = std::vector<uint8_t>;

std::string ovpn3_probe(const std::string &profile); // ovpn3_probe.cpp

// ---------------------------------------------------------------- logging

namespace {

std::mutex g_log_mutex;
std::wstring g_log_path;
const auto g_t0 = std::chrono::steady_clock::now();

void log(const std::string &msg)
{
    try
    {
        std::lock_guard lk(g_log_mutex);
        if (g_log_path.empty())
            g_log_path = std::wstring(ApplicationData::Current().LocalFolder().Path()) + L"\\spike.log";
        SYSTEMTIME st;
        GetLocalTime(&st);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_t0).count();
        char prefix[96];
        std::snprintf(prefix, sizeof prefix, "%02u:%02u:%02u.%03u +%lldms [t%lu] ",
                      st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, static_cast<long long>(ms), GetCurrentThreadId());
        std::ofstream f(g_log_path, std::ios::app | std::ios::binary);
        f << prefix << msg << "\n";
    }
    catch (...)
    {
    }
}

std::string narrow(hstring const &s)
{
    return to_string(s);
}

std::string describe_current_exception()
{
    try
    {
        throw;
    }
    catch (hresult_error const &e)
    {
        char buf[32];
        std::snprintf(buf, sizeof buf, "0x%08X ", static_cast<unsigned>(e.code().value));
        return std::string(buf) + narrow(e.message());
    }
    catch (std::exception const &e)
    {
        return e.what();
    }
    catch (...)
    {
        return "unknown exception";
    }
}

// Run f; log and swallow anything it throws so nothing crosses the ABI.
template <typename F>
void guarded(const char *where, F &&f)
{
    try
    {
        f();
    }
    catch (...)
    {
        log(std::string("EXCEPTION in ") + where + ": " + describe_current_exception());
    }
}

// ---------------------------------------------------------------- helpers

Bytes buffer_bytes(IBuffer const &b)
{
    return Bytes(b.data(), b.data() + b.Length());
}

Buffer make_buffer(const Bytes &v)
{
    Buffer b(static_cast<uint32_t>(v.size()));
    if (!v.empty())
        std::memcpy(b.data(), v.data(), v.size());
    b.Length(static_cast<uint32_t>(v.size()));
    return b;
}

void fill_packet_buffer(VpnPacketBuffer const &pb, const Bytes &v)
{
    auto b = pb.Buffer();
    if (v.size() > b.Capacity())
        throw std::runtime_error("frame larger than buffer capacity " + std::to_string(b.Capacity()));
    std::memcpy(b.data(), v.data(), v.size());
    b.Length(static_cast<uint32_t>(v.size()));
}

struct Options
{
    std::string proto = "udp";
    std::string port = "40001";
    bool creds = false;
    int delay = 0;               // seconds to sleep in Connect before Start
    std::string routes = "split"; // split | def1
    bool async = true;           // Append/Flush from a worker thread instead of callback output lists
    bool keep_handler = false;   // UDP: keep MessageReceived registered after Start
    bool keepalive = true;       // return a 'K' frame from GetKeepAlivePayload
    std::string ret = "input";   // Encapsulate async: what to do with the platform's packet buffer: input | drop
    bool trace = false;          // log every packet
    std::string assoc = "add";   // add (AddAndAssociateTransport) | old (AssociateTransport)
    std::string startfn = "start"; // start | main (StartWithMainTransport) | existing (StartExistingTransports)
    bool nothrottle = false;     // opt the host process out of power throttling
    bool probe = false;          // run the openvpn3 eval_config probe in Connect
    std::string hs = "full";     // pre-Start handshake: full | write | none
    int flush_every = 64;        // flush after this many appends
    size_t queue_cap = 4096;     // drop beyond this many queued jobs
};

Options parse_options(const std::string &xml)
{
    Options o;
    std::string body = xml;
    const auto a = xml.find("<![CDATA[");
    if (a != std::string::npos)
    {
        const auto b = xml.find("]]>", a);
        body = xml.substr(a + 9, b == std::string::npos ? std::string::npos : b - a - 9);
    }
    std::istringstream in(body);
    std::string line;
    while (std::getline(in, line))
    {
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        auto k = line.substr(0, eq);
        auto v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' '))
            v.pop_back();
        if (k == "proto") o.proto = v;
        else if (k == "port") o.port = v;
        else if (k == "creds") o.creds = v == "1";
        else if (k == "delay") o.delay = std::stoi(v);
        else if (k == "routes") o.routes = v;
        else if (k == "async") o.async = v == "1";
        else if (k == "keep_handler") o.keep_handler = v == "1";
        else if (k == "keepalive") o.keepalive = v == "1";
        else if (k == "ret") o.ret = v;
        else if (k == "trace") o.trace = v == "1";
        else if (k == "hs") o.hs = v;
        else if (k == "probe") o.probe = v == "1";
        else if (k == "nothrottle") o.nothrottle = v == "1";
        else if (k == "assoc") o.assoc = v;
        else if (k == "startfn") o.startfn = v;
        else if (k == "flush_every") o.flush_every = std::stoi(v);
        else if (k == "queue_cap") o.queue_cap = std::stoul(v);
    }
    return o;
}

// ---------------------------------------------------------------- session

struct Session : std::enable_shared_from_this<Session>
{
    Options opt;
    VpnChannel channel{nullptr};
    DatagramSocket udp{nullptr};
    StreamSocket tcp{nullptr};
    event_token msg_token{};
    bool tcp_mode = false;

    // pre-Start UDP inbox
    std::mutex in_m;
    std::condition_variable in_cv;
    std::deque<Bytes> inbox;
    std::atomic<bool> started{false};
    std::atomic<uint64_t> handler_after_start{0};

    // post-Start TCP reassembly (Decapsulate runs serially on the platform's thread)
    Bytes tcp_rx;

    // worker
    struct Job
    {
        bool send; // true: frame to server, false: packet to inject
        Bytes data;
        std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
    };
    struct Lat
    {
        std::atomic<uint64_t> n{0}, sum_us{0}, max_us{0}, over10ms{0};
        void add(uint64_t us)
        {
            n++;
            sum_us += us;
            if (us > 10000)
                over10ms++;
            uint64_t m = max_us;
            while (us > m && !max_us.compare_exchange_weak(m, us))
            {
            }
        }
        std::string str() const
        {
            return "n=" + std::to_string(n) + " avg=" + std::to_string(n ? sum_us / n : 0) + "us max=" + std::to_string(max_us) +
                   "us >10ms=" + std::to_string(over10ms);
        }
    };
    Lat lat_send, lat_recv, lat_flush;
    std::atomic<uint64_t> dst_logged{0};
    std::atomic<uint64_t> pool_retry{0}, dropped{0}, busy_us{0}, jobs_done{0};
    std::mutex q_m;
    std::condition_variable q_cv;
    std::deque<Job> queue;
    std::atomic<bool> stopping{false};
    std::thread worker;
    std::thread ticker;
    std::mutex tick_m;
    std::condition_variable tick_cv;

    // counters
    std::atomic<uint64_t> enc_calls{0}, enc_pkts{0}, dec_calls{0}, dec_frames{0}, ka_calls{0};
    std::atomic<int64_t> last_burst{-1};
    std::atomic<uint64_t> burst_gaps{0};

    Bytes frame(char type, const Bytes &payload) const
    {
        Bytes f;
        const size_t n = payload.size() + 1;
        if (tcp_mode)
        {
            f.push_back(static_cast<uint8_t>(n >> 8));
            f.push_back(static_cast<uint8_t>(n & 0xff));
        }
        f.push_back(static_cast<uint8_t>(type));
        f.insert(f.end(), payload.begin(), payload.end());
        return f;
    }

    void socket_write(const Bytes &f)
    {
        auto out = tcp_mode ? tcp.OutputStream() : udp.OutputStream();
        out.WriteAsync(make_buffer(f)).get();
        if (tcp_mode)
            out.FlushAsync().get();
    }

    Bytes tcp_read_exact(uint32_t n)
    {
        Bytes got;
        while (got.size() < n)
        {
            Buffer b(n - static_cast<uint32_t>(got.size()));
            auto r = tcp.InputStream().ReadAsync(b, b.Capacity(), InputStreamOptions::None).get();
            if (r.Length() == 0)
                throw std::runtime_error("tcp closed during pre-Start read");
            auto v = buffer_bytes(r);
            got.insert(got.end(), v.begin(), v.end());
        }
        return got;
    }

    Bytes tcp_read_frame()
    {
        auto h = tcp_read_exact(2);
        const uint32_t n = (h[0] << 8) | h[1];
        return tcp_read_exact(n);
    }

    void handle_frame(const Bytes &f, VpnPacketBufferList const *decapsulated)
    {
        if (f.empty())
            return;
        dec_frames++;
        const char t = static_cast<char>(f[0]);
        if (t == 'D')
        {
            Bytes pkt(f.begin() + 1, f.end());
            if (opt.async || !decapsulated)
                enqueue({false, std::move(pkt)});
            else
            {
                auto out = channel.GetVpnReceivePacketBuffer();
                fill_packet_buffer(out, pkt);
                decapsulated->Append(out);
            }
        }
        else if (t == 'B')
        {
            const int64_t seq = std::stoll(std::string(f.begin() + 1, f.end()));
            const int64_t prev = last_burst.exchange(seq);
            if (prev >= 0 && seq != prev + 1)
            {
                burst_gaps++;
                log("BURST GAP: prev=" + std::to_string(prev) + " got=" + std::to_string(seq));
            }
            if (seq < 3 || seq % 50 == 0)
                log("burst seq " + std::to_string(seq) + (started ? " (post-Start)" : " (pre-Start)"));
        }
        else if (t == 'K')
            log("keepalive reply from server");
        else
            log(std::string("unexpected frame type ") + t);
    }

    void enqueue(Job j)
    {
        if (opt.trace)
            log(std::string("enqueue ") + (j.send ? "send" : "receive") + " len " + std::to_string(j.data.size()));
        {
            std::lock_guard lk(q_m);
            if (queue.size() >= opt.queue_cap)
            {
                dropped++;
                return;
            }
            queue.push_back(std::move(j));
        }
        q_cv.notify_one();
    }

    void worker_main()
    {
        log("worker started");
        uint64_t sent = 0, injected = 0;
        while (true)
        {
            std::deque<Job> batch;
            {
                std::unique_lock lk(q_m);
                q_cv.wait(lk, [&] { return stopping || !queue.empty(); });
                if (stopping)
                    break;
                batch.swap(queue);
            }
            if (opt.trace)
                log("worker woke with " + std::to_string(batch.size()) + " jobs");
            bool any_send = false, any_inject = false;
            int pending = 0;
            auto flush = [&] {
                guarded("worker flush", [&] {
                    const auto t0 = std::chrono::steady_clock::now();
                    if (any_send)
                        channel.FlushVpnSendPacketBuffers();
                    if (any_inject)
                        channel.FlushVpnReceivePacketBuffers();
                    lat_flush.add(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                });
                any_send = any_inject = false;
                pending = 0;
            };
            // Get a buffer; if the pool is exhausted, flush what we have and retry once.
            auto get = [&](bool send) {
                try
                {
                    return send ? channel.GetVpnSendPacketBuffer() : channel.GetVpnReceivePacketBuffer();
                }
                catch (...)
                {
                    pool_retry++;
                    flush();
                    return send ? channel.GetVpnSendPacketBuffer() : channel.GetVpnReceivePacketBuffer();
                }
            };
            const auto busy0 = std::chrono::steady_clock::now();
            for (auto &j : batch)
            {
                guarded("worker job", [&] {
                    const auto qlat = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - j.t).count();
                    (j.send ? lat_send : lat_recv).add(qlat);
                    auto pb = get(j.send);
                    fill_packet_buffer(pb, j.data);
                    if (j.send)
                    {
                        channel.AppendVpnSendPacketBuffer(pb);
                        any_send = true;
                        if (++sent <= 3 || opt.trace)
                            log("worker appended send #" + std::to_string(sent) + " len " + std::to_string(j.data.size()));
                    }
                    else
                    {
                        channel.AppendVpnReceivePacketBuffer(pb);
                        any_inject = true;
                        if (++injected <= 3 || opt.trace)
                            log("worker appended receive #" + std::to_string(injected) + " len " + std::to_string(j.data.size()));
                    }
                });
                if (++pending >= opt.flush_every)
                    flush();
            }
            flush();
            busy_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - busy0).count();
            jobs_done += batch.size();
        }
        log("worker stopped");
    }

    // Logs gaps in a 1 s timer, to see whether the host is suspended while idle.
    void ticker_main()
    {
        log("ticker started");
        auto last = std::chrono::steady_clock::now();
        uint64_t n = 0;
        while (!stopping)
        {
            {
                std::unique_lock lk(tick_m);
                tick_cv.wait_for(lk, std::chrono::seconds(1), [&] { return stopping.load(); });
            }
            const auto now = std::chrono::steady_clock::now();
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
            last = now;
            ++n;
            if (gap > 1500)
                log("TICK GAP " + std::to_string(gap) + "ms");
            if (n % 10 == 0)
                log("tick " + std::to_string(n) + " enc_calls=" + std::to_string(enc_calls) + " enc_pkts=" + std::to_string(enc_pkts) +
                    " dec_calls=" + std::to_string(dec_calls) + " dec_frames=" + std::to_string(dec_frames) +
                    " ka=" + std::to_string(ka_calls) + " handler_after_start=" + std::to_string(handler_after_start) +
                    " burst_last=" + std::to_string(last_burst) + " burst_gaps=" + std::to_string(burst_gaps) +
                    "\n    worker jobs=" + std::to_string(jobs_done) + " busy=" + std::to_string(busy_us / 1000) + "ms (" +
                    std::to_string(jobs_done ? busy_us / jobs_done : 0) + "us/job) pool_retry=" + std::to_string(pool_retry) +
                    " dropped=" + std::to_string(dropped) +
                    "\n    lat_send " + lat_send.str() + "\n    lat_recv " + lat_recv.str() + "\n    flush " + lat_flush.str());
        }
        log("ticker stopped");
    }

    void stop_threads()
    {
        stopping = true;
        q_cv.notify_all();
        tick_cv.notify_all();
        if (worker.joinable())
            worker.join();
        if (ticker.joinable())
            ticker.join();
    }
};

// ---------------------------------------------------------------- plug-in

struct Plugin : implements<Plugin, IVpnPlugIn>
{
    std::mutex m;
    std::shared_ptr<Session> session;

    std::shared_ptr<Session> current()
    {
        std::lock_guard lk(m);
        return session;
    }

    void Connect(VpnChannel const &channel)
    {
        log("=== Connect");
        const auto t_connect = std::chrono::steady_clock::now();
        try
        {
            // idempotent: replace any leftover session
            if (auto old = current())
            {
                log("Connect: replacing leftover session");
                old->stop_threads();
            }

            auto s = std::make_shared<Session>();
            s->channel = channel;
            const auto cfg = channel.Configuration();
            s->opt = parse_options(narrow(cfg.CustomField()));
            s->tcp_mode = s->opt.proto == "tcp";
            const auto host = cfg.ServerHostNameList().GetAt(0);
            log("config: proto=" + s->opt.proto + " port=" + s->opt.port + " host=" + narrow(host.CanonicalName()) +
                " async=" + std::to_string(s->opt.async) + " routes=" + s->opt.routes + " creds=" + std::to_string(s->opt.creds) +
                " delay=" + std::to_string(s->opt.delay) + " keep_handler=" + std::to_string(s->opt.keep_handler) + " ret=" + s->opt.ret);

            if (s->opt.nothrottle)
            {
                PROCESS_POWER_THROTTLING_STATE pt{};
                pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
                pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
                pt.StateMask = 0; // explicitly not throttled
                const BOOL ok = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
                log("SetProcessInformation(PowerThrottling off) = " + std::to_string(ok) + " err=" + std::to_string(ok ? 0 : GetLastError()));
            }

            if (s->opt.probe)
            {
                const auto t0 = std::chrono::steady_clock::now();
                const auto r = ovpn3_probe("client\ndev tun\nproto udp\nremote vpn.example.net 1194\nauth-user-pass\n");
                log("ovpn3 probe (" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()) +
                    "ms): " + r);
            }

            if (s->opt.creds)
            {
                log("requesting credentials");
                auto r = channel.RequestCredentialsAsync(VpnCredentialType::UsernamePassword).get();
                auto pc = r ? r.PasskeyCredential() : nullptr;
                if (pc)
                {
                    pc.RetrievePassword();
                    log("credentials: user='" + narrow(pc.UserName()) + "' password_len=" + std::to_string(pc.Password().size()));
                }
                else
                    log("credentials: none returned");
            }

            // transport: associate before connecting
            if (s->tcp_mode)
            {
                s->tcp = StreamSocket();
                if (s->opt.assoc == "old")
                    channel.AssociateTransport(s->tcp, nullptr);
                else
                    channel.AddAndAssociateTransport(s->tcp, nullptr);
                s->tcp.ConnectAsync(host, to_hstring(s->opt.port)).get();
                log("tcp connected");
            }
            else
            {
                s->udp = DatagramSocket();
                std::weak_ptr<Session> weak = s;
                s->msg_token = s->udp.MessageReceived([weak](DatagramSocket const &, DatagramSocketMessageReceivedEventArgs const &a) {
                    guarded("MessageReceived", [&] {
                        auto self = weak.lock();
                        if (!self)
                            return;
                        auto r = a.GetDataReader();
                        Bytes v(r.UnconsumedBufferLength());
                        r.ReadBytes(v);
                        if (self->started)
                        {
                            if (++self->handler_after_start <= 3)
                                log("MessageReceived AFTER Start, len " + std::to_string(v.size()));
                            return;
                        }
                        {
                            std::lock_guard lk(self->in_m);
                            self->inbox.push_back(std::move(v));
                        }
                        self->in_cv.notify_one();
                    });
                });
                if (s->opt.assoc == "old")
                    channel.AssociateTransport(s->udp, nullptr);
                else
                    channel.AddAndAssociateTransport(s->udp, nullptr);
                s->udp.ConnectAsync(host, to_hstring(s->opt.port)).get();
                log("udp connected");
            }

            // pre-Start handshake on the associated socket
            std::string assigned;
            if (s->opt.hs != "full")
            {
                if (s->opt.hs == "write")
                {
                    s->socket_write(s->frame('H', {}));
                    log("sent hello (write-only handshake)");
                }
                assigned = "10.99.0.2";
                if (!s->tcp_mode && !s->opt.keep_handler)
                    s->udp.MessageReceived(s->msg_token);
            }
            else if (s->tcp_mode)
            {
                s->socket_write(s->frame('H', {}));
                log("tcp: sent hello");
                while (assigned.empty())
                {
                    auto f = s->tcp_read_frame();
                    if (!f.empty() && f[0] == 'C')
                        assigned.assign(f.begin() + 1, f.end());
                    else
                        s->handle_frame(f, nullptr);
                }
                // No further read is issued: the platform takes over the stream at Start.
            }
            else
            {
                for (int attempt = 0; attempt < 10 && assigned.empty(); ++attempt)
                {
                    s->socket_write(s->frame('H', {}));
                    log("udp: sent hello #" + std::to_string(attempt));
                    std::unique_lock lk(s->in_m);
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    while (assigned.empty() && s->in_cv.wait_until(lk, deadline, [&] { return !s->inbox.empty(); }))
                    {
                        auto f = std::move(s->inbox.front());
                        s->inbox.pop_front();
                        lk.unlock();
                        if (!f.empty() && f[0] == 'C')
                            assigned.assign(f.begin() + 1, f.end());
                        else
                            s->handle_frame(f, nullptr);
                        lk.lock();
                    }
                }
                if (!s->opt.keep_handler)
                {
                    s->udp.MessageReceived(s->msg_token);
                    log("udp: MessageReceived handler revoked");
                }
            }
            if (assigned.empty())
                throw std::runtime_error("no config from server");
            log("handshake done, assigned " + assigned + " after " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_connect).count()) + "ms");

            if (s->opt.delay > 0)
            {
                log("sleeping " + std::to_string(s->opt.delay) + "s before Start");
                std::this_thread::sleep_for(std::chrono::seconds(s->opt.delay));
                log("sleep done");
            }

            // Start
            auto v4 = single_threaded_vector<HostName>({HostName(to_hstring(assigned))});
            VpnRouteAssignment routes;
            auto inc = single_threaded_vector<VpnRoute>();
            auto exc = single_threaded_vector<VpnRoute>();
            if (s->opt.routes == "def1")
            {
                inc.Append(VpnRoute(HostName(L"0.0.0.0"), 1));
                inc.Append(VpnRoute(HostName(L"128.0.0.0"), 1));
                exc.Append(VpnRoute(host, 32));
            }
            else
                inc.Append(VpnRoute(HostName(L"10.99.0.0"), 24));
            routes.Ipv4InclusionRoutes(inc);
            routes.Ipv4ExclusionRoutes(exc);
            VpnNamespaceAssignment ns;

            {
                std::lock_guard lk(m);
                session = s;
            }
            s->started = true;
            IInspectable transport = s->tcp_mode ? IInspectable(s->tcp) : IInspectable(s->udp);
            if (s->opt.startfn == "main" || s->opt.startfn == "existing")
            {
                VpnDomainNameAssignment dns;
                if (s->opt.startfn == "main")
                    channel.StartWithMainTransport(v4.GetView(), nullptr, nullptr, routes, dns, 1400, 1450, false, transport);
                else
                    channel.StartExistingTransports(v4.GetView(), nullptr, nullptr, routes, dns, 1400, 1450, false);
            }
            else
                channel.Start(v4.GetView(), nullptr, nullptr, routes, ns, 1400, 1450, false, transport, nullptr);
            log("Start returned after " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_connect).count()) + "ms");

            s->worker = std::thread([s] { s->worker_main(); });
            s->ticker = std::thread([s] { s->ticker_main(); });
        }
        catch (...)
        {
            const auto what = describe_current_exception();
            log("Connect FAILED: " + what);
            guarded("SetErrorMessage", [&] { channel.SetErrorMessage(to_hstring("Spike: " + what)); });
        }
        log("=== Connect returns");
    }

    void Disconnect(VpnChannel const &channel)
    {
        log("=== Disconnect");
        guarded("Disconnect", [&] {
            std::shared_ptr<Session> s;
            {
                std::lock_guard lk(m);
                s.swap(session);
            }
            if (s)
            {
                s->stop_threads();
                log("final: enc_calls=" + std::to_string(s->enc_calls) + " enc_pkts=" + std::to_string(s->enc_pkts) +
                    " dec_calls=" + std::to_string(s->dec_calls) + " dec_frames=" + std::to_string(s->dec_frames) +
                    " ka=" + std::to_string(s->ka_calls) + " burst_last=" + std::to_string(s->last_burst) +
                    " burst_gaps=" + std::to_string(s->burst_gaps));
            }
            channel.Stop();
        });
    }

    void GetKeepAlivePayload(VpnChannel const &channel, VpnPacketBuffer &keepAlivePacket)
    {
        keepAlivePacket = nullptr;
        guarded("GetKeepAlivePayload", [&] {
            auto s = current();
            if (!s)
                return;
            log("GetKeepAlivePayload #" + std::to_string(++s->ka_calls));
            if (s->opt.keepalive)
            {
                auto pb = channel.GetVpnSendPacketBuffer();
                fill_packet_buffer(pb, s->frame('K', {}));
                keepAlivePacket = pb;
            }
        });
    }

    void Encapsulate(VpnChannel const &channel, VpnPacketBufferList const &packets, VpnPacketBufferList const &encapulatedPackets)
    {
        guarded("Encapsulate", [&] {
            auto s = current();
            if (!s)
                return;
            const auto call = ++s->enc_calls;
            std::vector<VpnPacketBuffer> back;
            uint32_t n = 0;
            while (packets.Size() > 0)
            {
                auto p = packets.RemoveAtBegin();
                ++n;
                auto raw = buffer_bytes(p.Buffer());
                if (raw.size() >= 20 && s->dst_logged++ < 15)
                {
                    char d[96];
                    if ((raw[0] >> 4) == 4)
                        std::snprintf(d, sizeof d, "v4 proto=%u %u.%u.%u.%u -> %u.%u.%u.%u len=%zu", raw[9], raw[12], raw[13], raw[14], raw[15], raw[16],
                                      raw[17], raw[18], raw[19], raw.size());
                    else
                        std::snprintf(d, sizeof d, "v%u len=%zu", raw[0] >> 4, raw.size());
                    log(std::string("outbound packet ") + d);
                }
                auto f = s->frame('D', raw);
                if (s->opt.async)
                {
                    s->enqueue({true, std::move(f)});
                    if (s->opt.ret == "input")
                        back.push_back(p);
                }
                else
                {
                    if (f.size() <= p.Buffer().Capacity())
                    {
                        fill_packet_buffer(p, f);
                        encapulatedPackets.Append(p);
                    }
                    else
                    {
                        auto out = channel.GetVpnSendPacketBuffer();
                        fill_packet_buffer(out, f);
                        encapulatedPackets.Append(out);
                        back.push_back(p);
                    }
                }
            }
            for (auto &p : back)
                packets.Append(p);
            s->enc_pkts += n;
            if (call <= 3 || call % 500 == 0 || s->opt.trace)
                log("Encapsulate #" + std::to_string(call) + " packets=" + std::to_string(n));
        });
    }

    void Decapsulate(VpnChannel const &, VpnPacketBuffer const &encapBuffer, VpnPacketBufferList const &decapsulatedPackets,
                     VpnPacketBufferList const &)
    {
        guarded("Decapsulate", [&] {
            auto s = current();
            if (!s)
                return;
            const auto call = ++s->dec_calls;
            auto bytes = buffer_bytes(encapBuffer.Buffer());
            if (call <= 3 || call % 500 == 0 || s->opt.trace)
                log("Decapsulate #" + std::to_string(call) + " len=" + std::to_string(bytes.size()));
            if (s->tcp_mode)
            {
                s->tcp_rx.insert(s->tcp_rx.end(), bytes.begin(), bytes.end());
                size_t off = 0;
                while (s->tcp_rx.size() - off >= 2)
                {
                    const size_t n = (s->tcp_rx[off] << 8) | s->tcp_rx[off + 1];
                    if (s->tcp_rx.size() - off - 2 < n)
                        break;
                    Bytes f(s->tcp_rx.begin() + off + 2, s->tcp_rx.begin() + off + 2 + n);
                    off += 2 + n;
                    s->handle_frame(f, &decapsulatedPackets);
                }
                s->tcp_rx.erase(s->tcp_rx.begin(), s->tcp_rx.begin() + off);
            }
            else
                s->handle_frame(bytes, &decapsulatedPackets);
        });
    }
};

// ---------------------------------------------------------------- background task + activation

std::mutex g_plugin_mutex;

struct VpnBackgroundTask : implements<VpnBackgroundTask, IBackgroundTask>
{
    void Run(IBackgroundTaskInstance const &task)
    {
        auto deferral = task.GetDeferral();
        guarded("Run", [&] {
            IVpnPlugIn plugin{nullptr};
            {
                std::lock_guard lk(g_plugin_mutex);
                auto props = CoreApplication::Properties();
                constexpr auto key = L"OvpnSpike.Plugin";
                if (props.HasKey(key))
                    plugin = props.Lookup(key).as<IVpnPlugIn>();
                else
                {
                    log("creating plug-in instance (pid " + std::to_string(GetCurrentProcessId()) + ")");
                    plugin = make<Plugin>();
                    props.Insert(key, plugin);
                }
            }
            VpnChannel::ProcessEventAsync(plugin, task.TriggerDetails());
        });
        deferral.Complete();
    }
};

struct TaskFactory : implements<TaskFactory, winrt::Windows::Foundation::IActivationFactory>
{
    IInspectable ActivateInstance() { return make<VpnBackgroundTask>(); }
};

} // namespace

extern "C" HRESULT __stdcall DllGetActivationFactory(HSTRING classId, void **factory) noexcept
{
    try
    {
        *factory = nullptr;
        uint32_t len = 0;
        const wchar_t *s = WindowsGetStringRawBuffer(classId, &len);
        if (std::wstring_view(s, len) == L"OvpnSpike.VpnBackgroundTask")
        {
            winrt::Windows::Foundation::IActivationFactory f = make<TaskFactory>();
            *factory = detach_abi(f);
            return S_OK;
        }
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    catch (...)
    {
        return to_hresult();
    }
}
