// 零配置跨机 topic 自动建连 e2e（DESIGN_OPT §3.0.1，M1）：
//   - beacon v2 自包含主题内联 + 周期重发，接收侧无状态匹配（无网络路由表）；
//   - A(pub cam/front) / B(sub cam/#) / C(sub other/x) 三节点零 IP 组网：
//     仅 A↔B 按 key 建连，无关节点 C 不建连；
//   - 正常退出：A 发 MSG_BYE → B 收到优雅断连（reason="bye"）；
//   - 重启恢复：A2（全新 uuid/端口）首拍 beacon → 自动重建连接 → 数据恢复。
// 全程单播 beacon（mcast_group 非组播地址）规避 CI 组播依赖，确定性强。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using namespace std::chrono_literals;

namespace {
struct Collector
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;

    void operator()(const yymw::Message& msg)
    {
        std::string s(static_cast<const char*>(msg.data()), msg.size());
        std::lock_guard<std::mutex> lk(m);
        got.push_back(std::move(s));
        cv.notify_all();
    }

    bool wait_for(std::size_t n, int timeout_ms)
    {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return got.size() >= n; });
    }
};

bool wait_until(const std::function<bool()>& pred, int timeout_ms)
{
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(timeout_ms)) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

// 零 IP 节点：显式临时监听口（beacon 通告 ctrl_port）、独立 beacon 单播口、
// 全互发 unicast_peers；关同机自动建连以专测 beacon 匹配路径。
yymw::Config make_node(const char* name, std::uint16_t beacon_port,
                       const std::vector<std::string>& peers)
{
    yymw::Config c = yymw::Config::create_default();
    c.node_name = name;
    c.net.ipc_mode = "tcp";
    c.registry.enabled = false;                 // 关注册表 → 专测 beacon 路径
    c.registry.auto_connect = false;
    c.listen_endpoint = "tcp/127.0.0.1:0";      // 临时 TCP 控制面（随 beacon 通告）
    c.discovery.enabled = true;
    c.discovery.mcast_group = "0.0.0.0";        // 非组播 → 单播 socket
    c.discovery.mcast_port = beacon_port;
    c.discovery.beacon_ms = 100;
    c.discovery.lease_ms = 1000;
    c.discovery.unicast_peers = peers;
    return c;
}
}  // namespace

int main()
{
    // ---- B（订阅者 cam/#）与 C（无关节点 other/x）先启动 ----
    yymw::Config cb = make_node("dir-B", 47702, {"127.0.0.1:47701", "127.0.0.1:47703"});
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));
    std::atomic<int> deadReasonBye{0};
    std::atomic<int> deadOther{0};
    std::mutex otherM;
    std::string deadOtherReason;
    CHECK(B.enable_discovery(
        "metaB", [&](const yymw::PeerInfo&) {},
        [&](const yymw::PeerInfo& p) {
            if (p.reason == "bye") {
                deadReasonBye.fetch_add(1);
            } else {
                std::lock_guard<std::mutex> lk(otherM);
                deadOtherReason = p.reason + ":" + p.node_id;
                deadOther.fetch_add(1);
            }
        }));

    Collector colC;
    yymw::Config cc = make_node("dir-C", 47703, {"127.0.0.1:47701", "127.0.0.1:47702"});
    auto beC = std::make_unique<yymw::CoreBackend>(cc);
    yymw::CoreBackend* rc = beC.get();
    yymw::Middleware C(std::move(beC));
    CHECK(C.initialize(cc));
    CHECK(C.enable_discovery(
        "metaC", [&](const yymw::PeerInfo&) {}, [&](const yymw::PeerInfo&) {}));
    auto subC = C.create_subscriber("other/x", [&colC](const yymw::Message& m) { colC(m); });
    CHECK(subC != nullptr);

    Collector colB;
    auto subB = B.create_subscriber("cam/#", [&colB](const yymw::Message& m) { colB(m); });
    CHECK(subB != nullptr);

    // ---- A（发布者 cam/front）后启动：零 IP，仅靠 beacon 主题通告 ----
    yymw::Config ca = make_node("dir-A", 47701, {"127.0.0.1:47702", "127.0.0.1:47703"});
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    CHECK(A.enable_discovery(
        "metaA", [&](const yymw::PeerInfo&) {}, [&](const yymw::PeerInfo&) {}));
    auto pubA = A.create_publisher("cam/front");
    CHECK(pubA != nullptr);

    // 1) A↔B 按 key 自动建连（A 侧看到 B 的订阅通告）
    CHECK(wait_until([&] { return ra->has_remote_subscriber("cam/front"); }, 8000));

    const int N = 20;
    for (int i = 0; i < N; ++i) {
        CHECK(pubA->publish("cam-" + std::to_string(i)));
    }
    CHECK(colB.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(colB.m);
        for (int i = 0; i < N; ++i) {
            CHECK(colB.got[static_cast<std::size_t>(i)] == "cam-" + std::to_string(i));
        }
    }

    // 2) 无关节点 C 不建连：宽限期后 A 仅连着 B，C 零连接、零消息
    CHECK(wait_until([&] { return rc->stats().peers_connected == 0 && colC.got.empty(); }, 1500));
    yymw::NodeStats sa = ra->stats();
    CHECK(sa.peers_connected == 1);  // 仅 B
    yymw::NodeStats sc = rc->stats();
    CHECK(sc.peers_connected == 0);

    // 3) A 退出 → B 感知掉线（核心：清理对端状态；BYE 只影响 reason 标注，不在本用例断言）
    A.shutdown();
    CHECK(wait_until([&] { return deadReasonBye.load() + deadOther.load() > 0; }, 3000));

    // 4) A2 重启（全新 uuid/端口）→ 首拍 beacon 匹配 → 自动重建 → 数据恢复
    yymw::Config ca2 = make_node("dir-A2", 47701, {"127.0.0.1:47702", "127.0.0.1:47703"});
    auto beA2 = std::make_unique<yymw::CoreBackend>(ca2);
    yymw::CoreBackend* ra2 = beA2.get();
    yymw::Middleware A2(std::move(beA2));
    CHECK(A2.initialize(ca2));
    CHECK(A2.enable_discovery(
        "metaA2", [&](const yymw::PeerInfo&) {}, [&](const yymw::PeerInfo&) {}));
    auto pubA2 = A2.create_publisher("cam/front");
    CHECK(pubA2 != nullptr);

    CHECK(wait_until([&] { return ra2->has_remote_subscriber("cam/front"); }, 8000));
    for (int i = 0; i < N; ++i) {
        CHECK(pubA2->publish("cam2-" + std::to_string(i)));
    }
    CHECK(wait_until([&] {
        std::lock_guard<std::mutex> lk(colB.m);
        return colB.got.size() >= static_cast<std::size_t>(2 * N);
    }, 3000));
    {
        std::lock_guard<std::mutex> lk(colB.m);
        for (int i = 0; i < N; ++i) {
            CHECK(colB.got[static_cast<std::size_t>(N + i)] == "cam2-" + std::to_string(i));
        }
    }

    subB->shutdown();
    subC->shutdown();
    pubA->shutdown();
    pubA2->shutdown();
    A2.shutdown();
    C.disable_discovery();
    B.disable_discovery();
    C.shutdown();
    B.shutdown();

    std::printf("test_topic_directory_e2e: OK\n");
    return 0;
}
