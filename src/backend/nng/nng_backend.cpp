// =============================================================================
// yymw nng transport backend — implementation (single translation unit).
// See nng_backend.h for the design. This file is additive: no zenoh/mw code is
// modified. Requires nng v2.x headers + libnng at link time.
// =============================================================================

#include "nng_backend.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>

#include <nng/nng.h>

#include "nng_internal.h"

namespace yymw {
namespace {

// Enable fast automatic reconnect on a dialer (200ms..2s backoff) and TCP
// keepalive as a last-resort half-open sweeper (OS default timers; the
// discovery lease, not keepalive, provides timely offline detection).
void tune_reconnect(nng_dialer d) {
    nng_dialer_set_ms(d, NNG_OPT_RECONNMINT, 200);
    nng_dialer_set_ms(d, NNG_OPT_RECONNMAXT, 2000);
    nng_dialer_set_bool(d, NNG_OPT_TCP_KEEPALIVE, true);  // ENOTSUP on non-tcp: ignored
}

constexpr const char* kLocalScope = "local";
constexpr const char* kRemoteScope = "remote";

}  // namespace

// =============================================================================
// Publisher backend (shared PUB socket owned by NngBackend)
// =============================================================================
class NngPublisherBackend final : public IPublisherBackend
{
public:
    NngPublisherBackend(NngBackend* be, std::string topic)
        : be_(be), topic_(std::move(topic))
    {
    }

    bool publish(const void* data, std::size_t size) override
    {
        nng_socket s;
        s.id = static_cast<std::uint32_t>(be_->pub_socket());
        if (s.id == 0) return false;  // PUB socket not bound (no listen_endpoint)

        auto wire = nng_be::frame(topic_, ++seq_, data, size);
        nng_msg* m = nullptr;
        if (nng_msg_alloc(&m, 0) != 0) { ++fails_; return false; }
        nng_msg_append(m, wire.data(), wire.size());
        int rv = nng_sendmsg(s, m, 0);  // takes ownership on success
        if (rv != 0) { nng_msg_free(m); ++fails_; return false; }
        ++published_;
        return true;
    }

    bool publish(ShmBuffer&& buffer) override
    {
        // No SHM plane yet: copy the buffer contents and send; then release.
        bool ok = publish(buffer.data(), buffer.size());
        buffer.release();
        return ok;
    }

    void shutdown() override {}  // socket lifetime owned by backend

    bool allocate_shm(std::size_t, ShmBuffer& out, std::string* err) override
    {
        (void)out;
        if (err) *err = "nng backend: shm not implemented (heap fallback)";
        return false;
    }
    [[nodiscard]] std::size_t shm_threshold() const override { return SIZE_MAX; }

    [[nodiscard]] std::uint64_t published_count() const override
    {
        return published_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t shm_published_count() const override { return 0; }
    [[nodiscard]] std::uint64_t alloc_failures() const override
    {
        return fails_.load(std::memory_order_relaxed);
    }

private:
    NngBackend* be_;
    std::string topic_;
    std::uint64_t seq_ = 0;
    std::atomic<std::uint64_t> published_{0};
    std::atomic<std::uint64_t> fails_{0};
};

// =============================================================================
// Subscriber backend (own SUB socket + recv thread)
// =============================================================================
class NngSubscriberBackend final : public ISubscriberBackend
{
public:
    NngSubscriberBackend() = default;
    ~NngSubscriberBackend() override { shutdown(); }

    /// connect_ep: explicit peer endpoint (from PeerInfo::endpoint); empty =
    /// fall back to Config.connect_endpoint.
    bool initialize(NngBackend* be, std::string topic, Subscriber::MessageHandler handler,
                    const std::string& connect_ep)
    {
        topic_ = std::move(topic);
        handler_ = std::move(handler);
        const std::string url =
            nng_be::to_nng_url(connect_ep.empty() ? be->get_config().connect_endpoint : connect_ep);
        if (url.empty()) return false;

        if (nng_sub0_open(&sock_) != 0) return false;
        char zero = 0;
        nng_sub0_socket_subscribe(sock_, &zero, 0);  // receive all, demux by topic
        nng_socket_set_size(sock_, NNG_OPT_RECVMAXSZ, static_cast<size_t>(1) << 30);

        nng_dialer d;
        if (nng_dial(sock_, url.c_str(), &d, NNG_FLAG_NONBLOCK) != 0) {
            nng_socket_close(sock_);
            sock_ = NNG_SOCKET_INITIALIZER;
            return false;
        }
        tune_reconnect(d);

        running_ = true;
        thread_ = std::thread([this] { recv_loop(); });
        return true;
    }

    void shutdown() override
    {
        if (!running_.exchange(false)) {
            if (thread_.joinable()) thread_.join();
            return;
        }
        nng_socket_close(sock_);  // unblocks recvmsg
        if (thread_.joinable()) thread_.join();
    }

    [[nodiscard]] std::uint64_t received_count() const override
    {
        return received_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t shm_received_count() const override { return 0; }
    [[nodiscard]] std::uint64_t attach_failures() const override { return 0; }
    [[nodiscard]] std::uint64_t duplicate_dropped() const override { return 0; }

private:
    void recv_loop()
    {
        while (running_) {
            nng_msg* m = nullptr;
            int rv = nng_recvmsg(sock_, &m, 0);
            if (rv == NNG_ECLOSED || rv == NNG_ESTOPPED) break;
            if (rv != 0) {
                if (!running_) break;
                nng_msleep(5);
                continue;
            }
            const std::uint8_t* body = static_cast<const std::uint8_t*>(nng_msg_body(m));
            std::size_t len = nng_msg_len(m);
            std::string topic;
            std::uint64_t seq = 0;
            const std::uint8_t* payload = nullptr;
            std::size_t plen = 0;
            if (nng_be::unframe(body, len, topic, seq, payload, plen) && topic == topic_) {
                ++received_;
                if (handler_) handler_(Message::make_copy(payload, plen, topic, seq));
            }
            nng_msg_free(m);
        }
    }

    nng_socket sock_ = NNG_SOCKET_INITIALIZER;
    std::string topic_;
    Subscriber::MessageHandler handler_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> received_{0};
};

// =============================================================================
// RPC server backend (REP socket + worker thread)
// =============================================================================
class NngRpcServerBackend final : public IRpcServerBackend
{
public:
    NngRpcServerBackend() = default;
    ~NngRpcServerBackend() override { shutdown(); }

    bool initialize(NngBackend* be, std::string service,
                    std::function<std::string(const std::string&)> handler)
    {
        service_ = std::move(service);
        handler_ = std::move(handler);
        const std::string url = nng_be::to_nng_url(be->get_config().rpc_listen_endpoint);
        if (url.empty()) return false;
        if (nng_rep0_open(&sock_) != 0) return false;
        if (nng_listen(sock_, url.c_str(), nullptr, 0) != 0) {
            nng_socket_close(sock_);
            return false;
        }
        running_ = true;
        thread_ = std::thread([this] { serve_loop(); });
        return true;
    }

    void shutdown() override
    {
        if (!running_.exchange(false)) {
            if (thread_.joinable()) thread_.join();
            return;
        }
        nng_socket_close(sock_);
        if (thread_.joinable()) thread_.join();
    }

private:
    void serve_loop()
    {
        while (running_) {
            nng_msg* m = nullptr;
            int rv = nng_recvmsg(sock_, &m, 0);
            if (rv == NNG_ECLOSED || rv == NNG_ESTOPPED) break;
            if (rv != 0) { if (!running_) break; nng_msleep(5); continue; }
            std::string req(static_cast<const char*>(nng_msg_body(m)), nng_msg_len(m));
            nng_msg_free(m);
            std::string reply = handler_ ? handler_(req) : std::string();
            nng_msg* out = nullptr;
            if (nng_msg_alloc(&out, 0) == 0) {
                nng_msg_append(out, reply.data(), reply.size());
                if (nng_sendmsg(sock_, out, 0) != 0) nng_msg_free(out);
            }
        }
    }

    nng_socket sock_ = NNG_SOCKET_INITIALIZER;
    std::string service_;
    std::function<std::string(const std::string&)> handler_;
    std::thread thread_;
    std::atomic<bool> running_{false};
};

// =============================================================================
// RPC client backend (REQ socket)
// =============================================================================
class NngRpcClientBackend final : public IRpcClientBackend
{
public:
    NngRpcClientBackend() = default;
    ~NngRpcClientBackend() override { shutdown(); }

    bool initialize(NngBackend* be, std::string service)
    {
        service_ = std::move(service);
        const std::string url = nng_be::to_nng_url(be->get_config().rpc_connect_endpoint);
        if (url.empty()) return false;
        if (nng_req0_open(&sock_) != 0) return false;
        nng_dialer d;
        if (nng_dial(sock_, url.c_str(), &d, NNG_FLAG_NONBLOCK) != 0) {
            nng_socket_close(sock_);
            return false;
        }
        tune_reconnect(d);
        return true;
    }

    std::string call(const std::string& request, std::uint64_t timeout_ms) override
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (sock_.id == 0) return {};
        if (nng_send(sock_, const_cast<char*>(request.data()), request.size(), 0) != 0) return {};
        nng_socket_set_ms(sock_, NNG_OPT_RECVTIMEO, static_cast<nng_duration>(timeout_ms));
        std::string reply;
        nng_msg* m = nullptr;
        int rv = nng_recvmsg(sock_, &m, 0);
        if (rv == 0 && m != nullptr) {
            reply.assign(static_cast<const char*>(nng_msg_body(m)), nng_msg_len(m));
            nng_msg_free(m);
        }
        return reply;
    }

    void call_async(const std::string& request, std::function<void(const std::string&)> reply,
                    std::uint64_t timeout_ms) override
    {
        std::string req = request;
        std::thread([this, req, reply, timeout_ms] {
            std::string r = call(req, timeout_ms);
            if (reply) reply(r);
        }).detach();
    }

    void shutdown() override
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (sock_.id != 0) { nng_socket_close(sock_); sock_ = NNG_SOCKET_INITIALIZER; }
    }

private:
    nng_socket sock_ = NNG_SOCKET_INITIALIZER;
    std::string service_;
    std::mutex mtx_;
};

// =============================================================================
// Backend manager
// =============================================================================
std::string make_node_id(const Config& cfg)
{
    if (!cfg.uuid.empty()) return cfg.uuid;
    std::random_device rd;
    char host[64] = {0};
    gethostname(host, sizeof(host) - 1);
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s-%d-%08x", host, static_cast<int>(getpid()), rd());
    return buf;
}

struct NngBackend::Impl
{
    Config config;
    bool initialized = false;
    nng_socket pub = NNG_SOCKET_INITIALIZER;  // shared PUB (bound to listen_endpoint)
    bool has_pub = false;

    // ---- discovery / liveness ----------------------------------------------
    struct Peer
    {
        nng_be::Beacon b;      // last announced fields
        std::string transport; // scheme of the pipe the beacon arrived on
        bool local = false;    // same shm domain
        int pipe_id = 0;
        std::chrono::steady_clock::time_point last_seen;
    };
    struct Event
    {
        bool alive;
        PeerInfo info;
    };

    std::string node_id, host_id, metadata;
    PeerAliveHandler on_alive;
    PeerDeadHandler on_dead;
    nng_socket beacon_pub = NNG_SOCKET_INITIALIZER;
    nng_socket beacon_sub = NNG_SOCKET_INITIALIZER;
    bool has_beacon_pub = false;
    std::uint64_t beacon_seq = 0;                  // beacon thread only
    std::atomic<bool> disc_running{false};
    std::atomic<bool> kick{false};                 // send a beacon ASAP (peer just connected)
    std::thread beacon_thread, recv_thread, reaper_thread, dispatch_thread;

    std::mutex mtx;                                 // guards roster/pipe_node/events
    std::condition_variable cv;                     // dispatch wakeup
    std::map<std::string, Peer> roster;             // node_id -> peer
    std::map<int, std::string> pipe_node;           // beacon pipe id -> node_id
    std::deque<Event> events;

    static PeerInfo make_info(const Peer& p, const char* reason)
    {
        PeerInfo i;
        i.node_id = p.b.node_id;
        i.host_id = p.b.host_id;
        i.scope = p.local ? kLocalScope : kRemoteScope;
        i.plane = p.local ? "shm" : "net";
        i.transport = p.transport;
        i.endpoint = p.b.pub_ep;
        i.metadata = p.b.metadata;
        i.reason = reason ? reason : "";
        return i;
    }

    void push_event_locked(Event e)
    {
        events.push_back(std::move(e));
        cv.notify_one();
    }

    // nng thread: connection-level signal. ADD_POST -> announce immediately so
    // the (re)connected peer learns about us without waiting a beacon period.
    // REM_POST -> FIN/RST seen: the peer behind this pipe is gone right now.
    static void on_pipe_ev(nng_pipe p, nng_pipe_ev ev, void* arg)
    {
        auto* self = static_cast<Impl*>(arg);
        if (ev == NNG_PIPE_EV_ADD_POST) {
            self->kick.store(true);
            return;
        }
        if (ev != NNG_PIPE_EV_REM_POST) return;
        std::lock_guard<std::mutex> lk(self->mtx);
        auto pi = self->pipe_node.find(p.id);
        if (pi == self->pipe_node.end()) return;
        std::string node = pi->second;
        self->pipe_node.erase(pi);
        auto ri = self->roster.find(node);
        if (ri == self->roster.end()) return;  // already reaped by lease
        self->push_event_locked(Event{false, make_info(ri->second, "disconnect")});
        self->roster.erase(ri);
    }

    void send_beacon()
    {
        if (!has_beacon_pub) return;
        std::string meta;
        {
            std::lock_guard<std::mutex> lk(mtx);
            meta = metadata;
        }
        auto payload = nng_be::encode_beacon(node_id, host_id, config.listen_endpoint, meta);
        auto wire = nng_be::frame(nng_be::kBeaconTopic, ++beacon_seq, payload.data(), payload.size());
        nng_msg* m = nullptr;
        if (nng_msg_alloc(&m, 0) != 0) return;
        nng_msg_append(m, wire.data(), wire.size());
        if (nng_sendmsg(beacon_pub, m, NNG_FLAG_NONBLOCK) != 0) nng_msg_free(m);
    }

    void beacon_loop()
    {
        const auto period = std::chrono::milliseconds(
            config.discovery.beacon_ms ? config.discovery.beacon_ms : 1000);
        auto next = std::chrono::steady_clock::now();
        while (disc_running.load()) {
            auto now = std::chrono::steady_clock::now();
            if (now >= next || kick.exchange(false)) {
                send_beacon();
                next = std::chrono::steady_clock::now() + period;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    void handle_beacon(const nng_be::Beacon& b, int pipe_id, const char* scheme)
    {
        // scope: host_id is authoritative; ipc/inproc can only be same kernel.
        bool local = (b.host_id == host_id) || !std::strcmp(scheme, "ipc") ||
                     !std::strcmp(scheme, "inproc") || !std::strcmp(scheme, "abstract");
        std::lock_guard<std::mutex> lk(mtx);
        pipe_node[pipe_id] = b.node_id;
        auto it = roster.find(b.node_id);
        const bool changed =
            it == roster.end() || it->second.b.metadata != b.metadata ||
            it->second.b.pub_ep != b.pub_ep || it->second.b.host_id != b.host_id ||
            it->second.local != local || it->second.transport != scheme;
        Peer& p = roster[b.node_id];
        p.b = b;
        p.transport = scheme;
        p.local = local;
        p.pipe_id = pipe_id;
        p.last_seen = std::chrono::steady_clock::now();
        if (changed) push_event_locked(Event{true, make_info(p, "")});
    }

    void recv_loop()
    {
        while (disc_running.load()) {
            nng_msg* m = nullptr;
            int rv = nng_recvmsg(beacon_sub, &m, 0);
            if (rv == NNG_ECLOSED || rv == NNG_ESTOPPED) break;
            if (rv != 0) {
                if (!disc_running.load()) break;
                nng_msleep(5);
                continue;
            }
            std::string topic;
            std::uint64_t seq = 0;
            const std::uint8_t* payload = nullptr;
            std::size_t plen = 0;
            const auto* body = static_cast<const std::uint8_t*>(nng_msg_body(m));
            if (nng_be::unframe(body, nng_msg_len(m), topic, seq, payload, plen) &&
                topic == nng_be::kBeaconTopic) {
                nng_be::Beacon b;
                if (nng_be::decode_beacon(payload, plen, b) && b.node_id != node_id) {
                    nng_pipe p = nng_msg_get_pipe(m);
                    const char* scheme = "?";
                    nng_pipe_get_scheme(p, &scheme);
                    handle_beacon(b, p.id, scheme);
                }
            }
            nng_msg_free(m);
        }
    }

    // Lease scanner: a peer that stops announcing (frozen host, network black
    // hole, power loss) is declared dead even though no FIN/RST ever arrives.
    void reaper_loop()
    {
        const auto lease = std::chrono::milliseconds(
            config.discovery.lease_ms ? config.discovery.lease_ms : 3000);
        auto scan = lease / 4;
        if (scan < std::chrono::milliseconds(20)) scan = std::chrono::milliseconds(20);
        if (scan > std::chrono::milliseconds(200)) scan = std::chrono::milliseconds(200);
        while (disc_running.load()) {
            std::this_thread::sleep_for(scan);
            std::lock_guard<std::mutex> lk(mtx);
            auto now = std::chrono::steady_clock::now();
            for (auto it = roster.begin(); it != roster.end();) {
                if (now - it->second.last_seen > lease) {
                    push_event_locked(Event{false, make_info(it->second, "lease_timeout")});
                    it = roster.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    // Single dispatcher => callbacks are strictly ordered and never run under mtx.
    void dispatch_loop()
    {
        std::unique_lock<std::mutex> lk(mtx);
        for (;;) {
            cv.wait(lk, [&] { return !events.empty() || !disc_running.load(); });
            if (events.empty() && !disc_running.load()) break;
            Event e = std::move(events.front());
            events.pop_front();
            lk.unlock();
            if (e.alive) { if (on_alive) on_alive(e.info); }
            else         { if (on_dead) on_dead(e.info); }
            lk.lock();
        }
    }

    void stop_discovery()
    {
        if (!disc_running.exchange(false)) return;
        if (beacon_sub.id != 0) nng_socket_close(beacon_sub);  // unblocks recv, ends pipe cbs
        if (recv_thread.joinable()) recv_thread.join();
        if (beacon_thread.joinable()) beacon_thread.join();
        if (reaper_thread.joinable()) reaper_thread.join();
        {
            std::lock_guard<std::mutex> lk(mtx);
            events.clear();
            cv.notify_all();
        }
        if (dispatch_thread.joinable()) dispatch_thread.join();
        if (has_beacon_pub) {
            nng_socket_close(beacon_pub);
            has_beacon_pub = false;
        }
        beacon_sub = NNG_SOCKET_INITIALIZER;
        beacon_pub = NNG_SOCKET_INITIALIZER;
        std::lock_guard<std::mutex> lk(mtx);
        roster.clear();
        pipe_node.clear();
        on_alive = nullptr;
        on_dead = nullptr;
    }
};

NngBackend::NngBackend(const Config& config) : pimpl_(std::make_unique<Impl>())
{
    pimpl_->config = config;
}

NngBackend::~NngBackend() { shutdown(); }

bool NngBackend::initialize()
{
    // nng v2 requires explicit library init; refcounted, process-lifetime.
    if (nng_init(nullptr) != 0) return false;

    const std::string listen = nng_be::to_nng_url(pimpl_->config.listen_endpoint);
    if (!listen.empty()) {
        if (nng_pub0_open(&pimpl_->pub) == 0) {
            if (nng_listen(pimpl_->pub, listen.c_str(), nullptr, 0) == 0) {
                pimpl_->has_pub = true;
            } else {
                nng_socket_close(pimpl_->pub);
                pimpl_->pub = NNG_SOCKET_INITIALIZER;
            }
        }
    }
    pimpl_->node_id = make_node_id(pimpl_->config);
    pimpl_->host_id = pimpl_->config.discovery.host_id.empty() ? nng_be::detect_host_id()
                                                               : pimpl_->config.discovery.host_id;
    pimpl_->initialized = true;
    return true;
}

void NngBackend::shutdown()
{
    if (!pimpl_) return;
    pimpl_->stop_discovery();
    if (pimpl_->has_pub) { nng_socket_close(pimpl_->pub); pimpl_->has_pub = false; }
    pimpl_->initialized = false;
    // Intentionally no nng_fini(): avoids shutdown-ordering hangs; nng_init is
    // refcounted and torn down at process exit.
}

bool NngBackend::is_initialized() const { return pimpl_ && pimpl_->initialized; }
const Config& NngBackend::get_config() const { return pimpl_->config; }
const char* NngBackend::backend_name() const { return "nng"; }

ShmMode NngBackend::effective_shm_mode() const { return ShmMode::Disabled; }
yyshm::ShmCapability NngBackend::shm_capability() const { return {}; }
yyshm::Provider* NngBackend::shm_provider() { return nullptr; }

int NngBackend::pub_socket() const { return pimpl_->has_pub ? static_cast<int>(pimpl_->pub.id) : 0; }

std::unique_ptr<IPublisherBackend> NngBackend::create_publisher(const std::string& topic)
{
    return std::make_unique<NngPublisherBackend>(this, topic);
}

std::unique_ptr<ISubscriberBackend> NngBackend::create_subscriber(
    const std::string& topic, Subscriber::MessageHandler handler)
{
    return create_subscriber(topic, std::move(handler), std::string());
}

std::unique_ptr<ISubscriberBackend> NngBackend::create_subscriber(
    const std::string& topic, Subscriber::MessageHandler handler,
    const std::string& connect_endpoint)
{
    auto sub = std::make_unique<NngSubscriberBackend>();
    if (!sub->initialize(this, topic, std::move(handler), connect_endpoint)) return nullptr;
    return sub;
}

bool NngBackend::enable_discovery(const std::string& metadata, PeerAliveHandler on_alive,
                                  PeerDeadHandler on_dead)
{
    auto& im = *pimpl_;
    if (im.disc_running.load()) return false;
    const auto& disc = im.config.discovery;
    if (disc.listen_endpoint.empty() && disc.peers.empty()) return false;  // nothing to discover with

    im.metadata = metadata;
    im.on_alive = std::move(on_alive);
    im.on_dead = std::move(on_dead);
    im.disc_running = true;
    im.dispatch_thread = std::thread([&im] { im.dispatch_loop(); });

    const std::string listen = nng_be::to_nng_url(disc.listen_endpoint);
    if (!listen.empty()) {
        if (nng_pub0_open(&im.beacon_pub) == 0) {
            if (nng_listen(im.beacon_pub, listen.c_str(), nullptr, 0) == 0) {
                im.has_beacon_pub = true;
            } else {
                nng_socket_close(im.beacon_pub);
                im.beacon_pub = NNG_SOCKET_INITIALIZER;
            }
        }
    }

    if (!disc.peers.empty()) {
        if (nng_sub0_open(&im.beacon_sub) == 0) {
            char zero = 0;
            nng_sub0_socket_subscribe(im.beacon_sub, &zero, 0);
            nng_pipe_notify(im.beacon_sub, NNG_PIPE_EV_ADD_POST, &Impl::on_pipe_ev, &im);
            nng_pipe_notify(im.beacon_sub, NNG_PIPE_EV_REM_POST, &Impl::on_pipe_ev, &im);
            for (const auto& peer : disc.peers) {
                const std::string url = nng_be::to_nng_url(peer);
                if (url.empty()) continue;
                nng_dialer d;
                if (nng_dial(im.beacon_sub, url.c_str(), &d, NNG_FLAG_NONBLOCK) != 0) continue;
                tune_reconnect(d);
            }
            im.recv_thread = std::thread([&im] { im.recv_loop(); });
        } else {
            im.beacon_sub = NNG_SOCKET_INITIALIZER;
        }
    }

    im.beacon_thread = std::thread([&im] { im.beacon_loop(); });
    im.reaper_thread = std::thread([&im] { im.reaper_loop(); });
    im.send_beacon();  // announce right away (peers already up get us immediately)
    return true;
}

bool NngBackend::update_discovery_metadata(const std::string& metadata)
{
    auto& im = *pimpl_;
    if (!im.disc_running.load()) return false;
    {
        std::lock_guard<std::mutex> lk(im.mtx);
        im.metadata = metadata;
    }
    im.kick.store(true);
    return true;
}

void NngBackend::disable_discovery()
{
    pimpl_->stop_discovery();
}

std::unique_ptr<IRpcServerBackend> NngBackend::create_rpc_server(
    const std::string& service, std::function<std::string(const std::string&)> handler)
{
    auto srv = std::make_unique<NngRpcServerBackend>();
    if (!srv->initialize(this, service, std::move(handler))) return nullptr;
    return srv;
}

std::unique_ptr<IRpcClientBackend> NngBackend::create_rpc_client(const std::string& service)
{
    auto cli = std::make_unique<NngRpcClientBackend>();
    if (!cli->initialize(this, service)) return nullptr;
    return cli;
}

std::unique_ptr<IBackendManager> create_nng_backend(const Config& config)
{
    return std::make_unique<NngBackend>(config);
}

}  // namespace yymw
