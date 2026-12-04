// M4 集成 e2e：验证发现信标驱动的自动组网端到端可用（DESIGN §9.1/§13.3）。
//   节点 A（发布者）TCP 监听随机端口并经 beacon 通告控制面端点；
//   节点 B（订阅者）经静态单播 beacon 收到 A → 自动发起 TCP 连接 → 握手 → 订阅
//   重放/广播 → A 的 SUB 表出现 B → 发布消息精确送达。
//   shm 关闭以强制走网络面，聚焦发现 + 建连 + 投递链路。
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
        {
            std::lock_guard<std::mutex> lk(m);
            got.push_back(std::move(s));
        }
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
        std::this_thread::sleep_for(20ms);
    }
    return pred();
}
}  // namespace

int main()
{
    // A：发布者 + beacon 通告（固定 beacon 单播口 47801，TCP 临时监听口由内核分配）
    yymw::Config ca = yymw::Config::create_default();
    ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca.node_name = "disc-A";
    ca.listen_endpoint = "tcp/127.0.0.1:0";
    ca.shm.mode = yymw::ShmMode::Disabled;
    ca.discovery.enabled = true;
    ca.discovery.mcast_group = "0.0.0.0";  // 非组播 → 单播 beacon
    ca.discovery.mcast_port = 47801;
    ca.discovery.beacon_ms = 80;
    ca.discovery.lease_ms = 6000;
    ca.discovery.unicast_peers = {"127.0.0.1:47802"};  // 通告给 B 的信标口

    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    std::atomic<int> aAlive{0};
    CHECK(A.enable_discovery(
        "metaA", [&](const yymw::PeerInfo&) { aAlive.fetch_add(1); },
        [&](const yymw::PeerInfo&) {}));

    // B：订阅者 + beacon 接收方（监听 47802），发现 A 后自动 TCP 连接
    yymw::Config cb = yymw::Config::create_default();
    cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb.node_name = "disc-B";
    cb.listen_endpoint = "tcp/127.0.0.1:0";
    cb.shm.mode = yymw::ShmMode::Disabled;
    cb.discovery.enabled = true;
    cb.discovery.mcast_group = "0.0.0.0";
    cb.discovery.mcast_port = 47802;
    cb.discovery.beacon_ms = 80;
    cb.discovery.lease_ms = 6000;
    cb.discovery.unicast_peers = {"127.0.0.1:47801"};

    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));
    std::atomic<int> bAlive{0};
    CHECK(B.enable_discovery(
        "metaB", [&](const yymw::PeerInfo&) { bAlive.fetch_add(1); },
        [&](const yymw::PeerInfo&) {}));

    Collector col;
    auto sub = B.create_subscriber("disc/topic", [&](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);
    auto pub = A.create_publisher("disc/topic");
    CHECK(pub != nullptr);

    // beacon 驱动自动建连（无显式 connect_endpoint）→ A 侧应看到 B 的订阅通告
    CHECK(wait_until([&] { return ra->has_remote_subscriber("disc/topic"); }, 8000));
    CHECK(wait_until([&] { return bAlive.load() > 0; }, 8000));  // B 上报 peer alive

    const int N = 40;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("disc-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 5000));
    {
        std::lock_guard<std::mutex> lk(col.m);
        CHECK(col.got.size() == static_cast<std::size_t>(N));  // 精确送达、去重后无重复
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(i)] == "disc-" + std::to_string(i));  // 顺序
        }
    }

    // 统计：双方均经 beacon 建立的连接计数可见
    CHECK(wait_until([&] { return rb->stats().peers_connected >= 1; }, 3000));

    sub->shutdown();
    pub->shutdown();
    A.disable_discovery();
    B.disable_discovery();
    B.shutdown();
    A.shutdown();

    std::printf("test_discovery_mw_e2e: all checks passed\n");
    return 0;
}
