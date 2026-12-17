// 同机 UDS 数据通道 e2e（DESIGN §6.2 IPC）：两个 CoreBackend 经 TCP 建连交换
// HELLO（含 UDS 通告端点与 kCapIpc 能力），同机对端 DATA 帧默认走 Unix domain
// socket。断言：
//   - 订阅者收齐 N 条且内容/顺序正确；
//   - 消息 transport 标注为 "ipc"（证明确走了 UDS，而非 TCP 回退）；
//   - 发布者 stats().ipc_sent ≥ N、订阅者 stats().ipc_recv ≥ N。
// 同时验证 net.ipc_mode="tcp" 显式关闭 UDS 后数据仍可靠送达（回退 TCP）。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

namespace {
struct Collector
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;
    std::vector<std::string> transports;

    void operator()(const yymw::Message& msg)
    {
        std::string s(static_cast<const char*>(msg.data()), msg.size());
        std::string tr = msg.transport();
        {
            std::lock_guard<std::mutex> lk(m);
            got.push_back(std::move(s));
            transports.push_back(std::move(tr));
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
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}
}  // namespace

TEST_CASE( "pubsub ipc e2e: same-host data frames go via UDS by default" )
{
    // A：发布端（零配置自动 listen + 注册表通告）
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-ipc-e2e";
    ca.node_name = "ipc-node-A";
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));

    // B：订阅端（零配置扫描注册表自动发现 A 并直连）
    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-ipc-e2e";
    cb.node_name = "ipc-node-B";
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.createSubscriber("ipc/topic", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);
    auto pub = A.createPublisher("ipc/topic");
    CHECK(pub != nullptr);

    // 等待建连 + B 的订阅通告传播到 A——此时 HELLO 已交换，UDS 对端登记完成
    CHECK(wait_until([&] { return ra->hasRemoteSubscriber("ipc/topic"); }, 3000));
    // 再等对端把 A 的 UDS 路径也登记好（A 的 HELLO → B on_peer_up）
    std::this_thread::sleep_for(100ms);

    const int N = 40;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("ipc-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(col.m);
        // REQUIRE：size 不足时中止本用例，防 got[] 越界（UB，mingw 下崩溃）
        REQUIRE(col.got.size() >= static_cast<std::size_t>(N));
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(i)] ==
                  "ipc-" + std::to_string(i));  // 顺序+内容
            CHECK(col.transports[static_cast<std::size_t>(i)] ==
                  "ipc");  // 默认同机走 UDS 通道
        }
    }

    // 指标可见性：UDS 计数应覆盖数据帧
    yymw::NodeStats sa = ra->stats();
    CHECK(sa.peers_connected >= 1);
    CHECK(sa.ipc_sent >= static_cast<std::uint64_t>(N));
    yymw::NodeStats sb = rb->stats();
    CHECK(sb.ipc_recv >= static_cast<std::uint64_t>(N));

    sub->shutdown();
    pub->shutdown();
    B.shutdown();
    A.shutdown();
}

TEST_CASE( "pubsub ipc e2e: ipc_mode=tcp disables UDS and falls back to TCP" )
{
    // A：发布端（零配置自动 listen + 注册表通告）
    yymw::Config ca2 = yymw::Config::createDefault();
    ca2.registry.segment_name = "yymw-test-ipc-e2e-tcp";
    ca2.node_name = "noipc-node-A";
    ca2.net.ipc_mode = "tcp";
    auto beA2 = std::make_unique<yymw::CoreBackend>(ca2);
    yymw::CoreBackend* ra2 = beA2.get();
    yymw::Middleware A2(std::move(beA2));
    CHECK(A2.initialize(ca2));

    // B：订阅端（零配置扫描注册表自动发现 A 并直连）
    yymw::Config cb2 = yymw::Config::createDefault();
    cb2.registry.segment_name = "yymw-test-ipc-e2e-tcp";
    cb2.node_name = "noipc-node-B";
    cb2.net.ipc_mode = "tcp";
    auto beB2 = std::make_unique<yymw::CoreBackend>(cb2);
    yymw::Middleware B2(std::move(beB2));
    CHECK(B2.initialize(cb2));

    Collector col2;
    auto sub2 = B2.createSubscriber("ipc/topic2", [&col2](const yymw::Message& m) { col2(m); });
    CHECK(sub2 != nullptr);
    auto pub2 = A2.createPublisher("ipc/topic2");
    CHECK(pub2 != nullptr);

    CHECK(wait_until([&] { return ra2->hasRemoteSubscriber("ipc/topic2"); }, 3000));
    const int N = 40;
    for (int i = 0; i < N; ++i) {
        CHECK(pub2->publish("noipc-" + std::to_string(i)));
    }
    CHECK(col2.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(col2.m);
        // REQUIRE：size 不足时中止本用例，防 got[] 越界（UB，mingw 下崩溃）
        REQUIRE(col2.got.size() >= static_cast<std::size_t>(N));
        for (int i = 0; i < N; ++i) {
            CHECK(col2.got[static_cast<std::size_t>(i)] == "noipc-" + std::to_string(i));
            CHECK(col2.transports[static_cast<std::size_t>(i)] != "ipc");
        }
        yymw::NodeStats s2 = ra2->stats();
        CHECK(s2.ipc_sent == 0);
    }

    sub2->shutdown();
    pub2->shutdown();
    B2.shutdown();
    A2.shutdown();
}
