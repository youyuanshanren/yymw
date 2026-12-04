// =============================================================================
// transport_demo.cpp — end-to-end demo of yymw pub/sub/RPC via the PUBLIC API,
// backend-agnostic. The transport (nng / zenoh) is chosen at BUILD time
// (YYMW_TRANSPORT); this demo never names a backend: default-constructed
// Middleware + initialize(cfg) is all it takes. Proves Publisher/Subscriber/
// Rpc* work unchanged across machines (PC <-> Android), for large payloads,
// and that discovery + offline detection (disconnect and lease timeout) work.
//
// Roles:
//   pub  <listen_ep> [size_kb] [count] [beacon_listen] [peer_beacon_eps...]
//        bind PUB, publish count frames of size_kb KB; with a beacon endpoint it
//        also announces itself (metadata "pub:...") so subscribers can discover it
//   sub  <connect_ep> [seconds]            dial PUB, count + verify received frames
//   rpcsrv <listen_ep>                     REP echo server
//   rpccli <connect_ep>                    REQ client, sends a few calls
//   node <beacon_listen> <seconds> <metadata> [peer_beacon_eps...]
//        discovery-only node: prints every ALIVE/DEAD event with scope/plane
//   disc_sub <beacon_listen> <seconds> [peer_beacon_eps...]
//        discovers peers announcing "pub:*", prints the local/remote + shm/net
//        decision, subscribes to the discovered endpoint and verifies frames
//
// Endpoint strings are zenoh-style ("tcp/192.168.42.1:7555") and are converted
// to nng URLs internally by the backend.
// =============================================================================

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yymw/config.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_server.h"
#include "yymw/subscriber.h"


namespace {

const char* kTopic = "yymw/frame";
const char* kService = "yymw/echo";

// wall-clock ms since start, for readable event timelines
std::atomic<std::int64_t> g_t0{0};
std::int64_t now_ms()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
void set_t0() { g_t0.store(now_ms()); }
double elapsed_s() { return (now_ms() - g_t0.load()) / 1000.0; }

void print_peer(const char* ev, const yymw::PeerInfo& p)
{
    std::printf("[%7.2fs] %-5s node=%s scope=%s plane=%s transport=%s ep=%s host=%s%s%s meta='%s'\n",
                elapsed_s(), ev, p.node_id.c_str(), p.scope.c_str(), p.plane.c_str(),
                p.transport.c_str(), p.endpoint.empty() ? "-" : p.endpoint.c_str(),
                p.host_id.c_str(), p.reason.empty() ? "" : " reason=", p.reason.c_str(),
                p.metadata.c_str());
    std::fflush(stdout);
}

void apply_discovery(yymw::Config& cfg, const std::string& listen, int argc, char** argv, int first)
{
    cfg.discovery.listen_endpoint = listen;
    for (int i = first; i < argc; ++i) cfg.discovery.peers.emplace_back(argv[i]);
}

// Deterministic payload + a simple checksum so the subscriber can verify.
void fill(std::vector<uint8_t>& v, uint64_t frame_idx)
{
    uint64_t s = frame_idx * 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < v.size(); ++i) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        v[i] = static_cast<uint8_t>((s >> 33) & 0xff);
    }
}
uint64_t checksum(const void* data, size_t n)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 1469598103934665603ull;  // FNV-1a 64
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

yymw::Config base_config()
{
    yymw::Config c = yymw::Config::create_default();
    // nng streams large messages natively -> disable middleware chunking to
    // exercise the single-message path. (Leaving it on also works.)
    c.chunked.enabled = false;
    return c;
}

int do_pub(int argc, char** argv)
{
    const std::string listen = argv[2];
    size_t size_kb = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 1024;
    int count = argc > 4 ? std::atoi(argv[4]) : 20;
    const bool with_discovery = argc > 5 && std::strcmp(argv[5], "-") != 0;

    auto cfg = base_config();
    cfg.listen_endpoint = listen;
    if (with_discovery) apply_discovery(cfg, argv[5], argc, argv, 6);
    yymw::Middleware mw;  // 后端由编译期决定（YYMW_TRANSPORT），demo 不感知
    if (!mw.initialize(cfg)) { std::fprintf(stderr, "init failed\n"); return 1; }
    set_t0();
    std::printf("[pub] backend=%s listen=%s size=%zuKB count=%d\n", mw.backend_name(),
                listen.c_str(), size_kb, count);
    if (with_discovery) {
        const std::string meta = "pub:format=raw size_kb=" + std::to_string(size_kb) + " fps=5";
        if (!mw.enable_discovery(meta, [](const yymw::PeerInfo& p) { print_peer("ALIVE", p); },
                                 [](const yymw::PeerInfo& p) { print_peer("DEAD", p); })) {
            std::printf("[pub] discovery not enabled (no beacon endpoint)\n");
        } else {
            std::printf("[pub] discovery on, announcing '%s'\n", meta.c_str());
        }
    }

    auto pub = mw.create_publisher(kTopic);
    std::vector<uint8_t> buf(size_kb * 1024);
    for (int i = 1; i <= count; ++i) {
        fill(buf, i);
        if (!pub->publish(buf.data(), buf.size())) {
            std::fprintf(stderr, "[pub] publish #%d failed\n", i);
        } else if (i % 5 == 0 || i == count) {
            std::printf("[%7.2fs][pub] sent #%d (checksum=%llu)\n", elapsed_s(), i,
                        (unsigned long long)checksum(buf.data(), buf.size()));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::printf("[pub] published_count=%llu\n", (unsigned long long)pub->published_count());
    std::printf("[pub] staying up 6s for drain, then exit\n"); fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(6));
    mw.disable_discovery();
    pub->shutdown();
    mw.shutdown();
    return 0;
}

int do_sub(int argc, char** argv)
{
    const std::string connect = argv[2];
    int seconds = argc > 3 ? std::atoi(argv[3]) : 10;

    auto cfg = base_config();
    cfg.connect_endpoint = connect;
    yymw::Middleware mw;  // 后端由编译期决定（YYMW_TRANSPORT），demo 不感知
    if (!mw.initialize(cfg)) { std::fprintf(stderr, "init failed\n"); return 1; }
    set_t0();
    std::printf("[sub] backend=%s connect=%s\n", mw.backend_name(), connect.c_str());

    std::atomic<uint64_t> got{0}, bad{0}, bytes{0};
    auto sub = mw.create_subscriber(kTopic, [&](const yymw::Message& m) {
        ++got;
        bytes += m.size();
        // Verify frame_idx via checksum: recompute expected for msg id.
        std::vector<uint8_t> tmp(m.size());
        fill(tmp, m.msg_id());
        if (checksum(tmp.data(), tmp.size()) != checksum(m.data(), m.size())) ++bad;
        std::printf("[%7.2fs][sub] #%llu id=%llu size=%zu\n", elapsed_s(),
                    (unsigned long long)got.load(), (unsigned long long)m.msg_id(), m.size());
    });

    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    std::printf("[sub] received=%llu corrupt=%llu total_bytes=%llu\n",
                (unsigned long long)got.load(), (unsigned long long)bad.load(),
                (unsigned long long)bytes.load());
    sub->shutdown();
    mw.shutdown();
    return 0;
}

// Discovery-only node: just prints what the middleware decides about peers.
//   node <beacon_listen> <seconds> <metadata> [peer_beacon_eps...]
int do_node(int argc, char** argv)
{
    if (argc < 5) {
        std::fprintf(stderr, "usage: node <beacon_listen> <seconds> <metadata> [peers...]\n");
        return 2;
    }
    const int seconds = std::atoi(argv[3]);
    const std::string meta = argv[4];
    auto cfg = base_config();
    apply_discovery(cfg, argv[2], argc, argv, 5);
    cfg.discovery.metadata = meta;
    yymw::Middleware mw;  // 后端由编译期决定（YYMW_TRANSPORT），demo 不感知
    if (!mw.initialize(cfg)) { std::fprintf(stderr, "init failed\n"); return 1; }
    set_t0();
    std::printf("[node] backend=%s beacon=%s peers=%zu\n", mw.backend_name(), argv[2],
                cfg.discovery.peers.size());
    if (!mw.enable_discovery(meta, [](const yymw::PeerInfo& p) { print_peer("ALIVE", p); },
                             [](const yymw::PeerInfo& p) { print_peer("DEAD", p); })) {
        std::fprintf(stderr, "discovery not enabled\n"); return 1;
    }
    for (int i = 0; i < seconds; ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
    mw.disable_discovery();
    mw.shutdown();
    return 0;
}

// Subscriber that relies on discovery: finds peers announcing "pub:*", prints
// the local(shm)/remote(net) decision, subscribes to the discovered endpoint,
// and re-subscribes if that peer re-announces with a different endpoint.
//   disc_sub <beacon_listen> <seconds> [peer_beacon_eps...]
int do_disc_sub(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: disc_sub <beacon_listen> <seconds> [peers...]\n");
        return 2;
    }
    const int seconds = std::atoi(argv[3]);
    auto cfg = base_config();
    apply_discovery(cfg, argv[2], argc, argv, 4);
    cfg.discovery.metadata = "sub:wants=frames";
    yymw::Middleware mw;  // 后端由编译期决定（YYMW_TRANSPORT），demo 不感知
    if (!mw.initialize(cfg)) { std::fprintf(stderr, "init failed\n"); return 1; }
    set_t0();

    std::mutex m;
    std::string current_ep;                       // endpoint we are subscribed to
    std::unique_ptr<yymw::Subscriber> sub;        // current subscription
    std::atomic<uint64_t> got{0}, bad{0};
    auto handler = [&](const yymw::Message& msg) {
        std::vector<uint8_t> tmp(msg.size());
        fill(tmp, msg.msg_id());
        if (checksum(tmp.data(), tmp.size()) != checksum(msg.data(), msg.size())) ++bad;
        if (++got % 5 == 0 || got <= 2)
            std::printf("[%7.2fs][disc_sub] frame id=%llu size=%zu (got=%llu bad=%llu)\n",
                        elapsed_s(), (unsigned long long)msg.msg_id(), msg.size(),
                        (unsigned long long)got.load(), (unsigned long long)bad.load());
    };

    bool ok = mw.enable_discovery(
        cfg.discovery.metadata,
        [&](const yymw::PeerInfo& p) {
            print_peer("ALIVE", p);
            if (p.metadata.rfind("pub:", 0) != 0 || p.endpoint.empty()) return;
            std::lock_guard<std::mutex> lk(m);
            if (p.endpoint == current_ep) {
                std::printf("[%7.2fs][disc_sub] pub re-announced on %s (dialer already reconnecting)\n",
                            elapsed_s(), p.endpoint.c_str());
                return;
            }
            if (sub) sub->shutdown();
            current_ep = p.endpoint;
            // 投递面决策由中间件给出：local->shm, remote->net。shm 数据面尚未接入，
            // 这里两端都经 nng 订阅，但端点/通道选择由 PeerInfo 驱动。
            sub = mw.create_subscriber(kTopic, handler, p.endpoint);
            std::printf("[%7.2fs][disc_sub] -> subscribe '%s' via plane=%s (%s)\n", elapsed_s(),
                        p.endpoint.c_str(), p.plane.c_str(), p.scope.c_str());
            std::fflush(stdout);
        },
        [&](const yymw::PeerInfo& p) {
            print_peer("DEAD", p);
        });
    if (!ok) { std::fprintf(stderr, "discovery not enabled\n"); return 1; }

    for (int i = 0; i < seconds; ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
    std::printf("[disc_sub] done: frames=%llu bad=%llu\n", (unsigned long long)got.load(),
                (unsigned long long)bad.load());
    mw.disable_discovery();
    if (sub) sub->shutdown();
    mw.shutdown();
    return 0;
}

int do_rpcsrv(int argc, char** argv)
{
    auto cfg = base_config();
    cfg.rpc_listen_endpoint = argv[2];
    yymw::Middleware mw;  // 后端由编译期决定（YYMW_TRANSPORT），demo 不感知
    if (!mw.initialize(cfg)) { std::fprintf(stderr, "init failed\n"); return 1; }
    std::printf("[rpcsrv] backend=%s listen=%s\n", mw.backend_name(), argv[2]);
    auto srv = mw.create_rpc_server(kService, [](const std::string& req) {
        std::printf("[rpcsrv] handle: %s\n", req.c_str()); fflush(stdout);
        return "echo:" + req;
    });
    std::printf("[rpcsrv] up 20s\n");
    std::this_thread::sleep_for(std::chrono::seconds(20));
    srv->shutdown();
    mw.shutdown();
    return 0;
}

int do_rpccli(int argc, char** argv)
{
    auto cfg = base_config();
    cfg.rpc_connect_endpoint = argv[2];
    yymw::Middleware mw;  // 后端由编译期决定（YYMW_TRANSPORT），demo 不感知
    if (!mw.initialize(cfg)) { std::fprintf(stderr, "init failed\n"); return 1; }
    std::printf("[rpccli] backend=%s connect=%s\n", mw.backend_name(), argv[2]);
    auto cli = mw.create_rpc_client(kService);
    for (int i = 1; i <= 3; ++i) {
        std::string req = "ping-" + std::to_string(i);
        std::string rep = cli->call(req, 3000);
        std::printf("[rpccli] call(%s) -> '%s'\n", req.c_str(), rep.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    cli->shutdown();
    mw.shutdown();
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::fprintf(stderr,
            "usage: nng_demo <role> <endpoint> [args]\n"
            "  pub <listen_ep> [size_kb] [count] [beacon_listen|-] [peer_beacon_eps...]\n"
            "  sub <connect_ep> [seconds]\n"
            "  rpcsrv <listen_ep>\n"
            "  rpccli <connect_ep>\n"
            "  node <beacon_listen> <seconds> <metadata> [peer_beacon_eps...]\n"
            "  disc_sub <beacon_listen> <seconds> [peer_beacon_eps...]\n");
        return 2;
    }
    set_t0();
    const std::string role = argv[1];
    if (role == "pub") return do_pub(argc, argv);
    if (role == "sub") return do_sub(argc, argv);
    if (role == "rpcsrv") return do_rpcsrv(argc, argv);
    if (role == "rpccli") return do_rpccli(argc, argv);
    if (role == "node") return do_node(argc, argv);
    if (role == "disc_sub") return do_disc_sub(argc, argv);
    std::fprintf(stderr, "unknown role\n");
    return 2;
}
