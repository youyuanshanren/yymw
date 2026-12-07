// =============================================================================
// discovery_demo — DiscoveryManager / PeerInfo（DESIGN §9）：静态单播 beacon
// 自动发现 → 自动建连 → 数据面自组网 → 掉线检测（lease_timeout）。
//   两节点互发单播 beacon（mcast_group="0.0.0.0" 关闭组播），发现后无需显式
//   connect_endpoint 即自动建连并交换订阅，发布直接送达。
//   B.disable_discovery() 后 beacon 停发，A 在租约到期后收到 on_dead。
// =============================================================================
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yymw/backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
    // ---- A：发布者，beacon 单播口 47801，通告给 B ----
    yymw::Config ca = yymw::Config::create_default();
    ca.node_name = "disc-A";
    ca.listen_endpoint = "tcp/127.0.0.1:0";
    ca.shm.mode = yymw::ShmMode::Disabled;
    ca.registry.enabled = false;
    ca.discovery.enabled = true;
    ca.discovery.mcast_group = "0.0.0.0";  // 非组播 → 单播 beacon
    ca.discovery.mcast_port = 47801;
    ca.discovery.beacon_ms = 100;
    ca.discovery.lease_ms = 700;
    ca.discovery.unicast_peers = {"127.0.0.1:47802"};
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));

    // ---- B：订阅者，beacon 单播口 47802，通告给 A ----
    yymw::Config cb = ca;
    cb.node_name = "disc-B";
    cb.discovery.mcast_port = 47802;
    cb.discovery.unicast_peers = {"127.0.0.1:47801"};
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    // ---- 互相 enable_discovery：on_alive 应双方触发 ----
    std::atomic<int> aAlive{0}, bAlive{0};
    std::string aPeerMeta, bPeerMeta;
    CHECK(A->enable_discovery("meta-from-A",
                              [&](const yymw::PeerInfo& p) {
                                  aAlive.fetch_add(1);
                                  aPeerMeta = p.metadata;
                              },
                              [&](const yymw::PeerInfo&) {}));
    CHECK(B->enable_discovery("meta-from-B",
                              [&](const yymw::PeerInfo& p) {
                                  bAlive.fetch_add(1);
                                  bPeerMeta = p.metadata;
                              },
                              [&](const yymw::PeerInfo&) {}));

    // beacon 驱动自动建连（无显式 connect_endpoint）
    std::atomic<int> recv{0};
    auto sub = B->create_subscriber("disc/topic", [&](const yymw::Message&) {
        recv.fetch_add(1);
    });
    CHECK(sub != nullptr);
    auto pub = A->create_publisher("disc/topic");
    CHECK(pub != nullptr);

    for (int i = 0; i < 150 && (bAlive.load() == 0 || recv.load() == 0); ++i) {
        pub->publish("disc-" + std::to_string(recv.load()));
        std::this_thread::sleep_for(20ms);
    }
    CHECK(bAlive.load() > 0);        // B 收到 A 的 beacon → on_alive
    CHECK(recv.load() > 0);          // 自动建连 + 订阅传播 → 数据送达
    std::printf("discovery: B alive=%d meta='%s' recv=%d\n", bAlive.load(),
                bPeerMeta.c_str(), recv.load());

    // ---- 掉线检测：B 停发 beacon → A 在租约后收到 on_dead(lease_timeout) ----
    std::atomic<bool> dead{false};
    std::string dead_reason;
    CHECK(A->enable_discovery("meta-from-A",
                              [&](const yymw::PeerInfo&) {},
                              [&](const yymw::PeerInfo& p) {
                                  dead.store(true);
                                  dead_reason = p.reason;
                              }));
    // 注：重复 enable 返回已有状态时仍会更新回调（见库实现）；等待租约判死
    B->disable_discovery();
    // 判死可能来自两条路径：beacon 租约超时（lease_ms）或 TCP 断开/keepalive
    // （net.peer_timeout_ms，默认 5s）。取较长者等待。
    for (int i = 0; i < 600 && !dead.load(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(dead.load());  // 租约超时判死
    std::printf("dead reason: %s\n", dead_reason.c_str());

    sub->shutdown();
    pub->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("discovery_demo: PASS\n");
    return 0;
}
