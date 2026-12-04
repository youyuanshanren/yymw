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

int main()
{
    // =================================================================
    // Part 1：默认 ipc_mode="uds"，同机数据帧走 UDS
    // =================================================================
    // A：监听端（发布者）
    yymw::Config ca = yymw::Config::create_default();
    ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca.node_name = "ipc-node-A";
    ca.listen_endpoint = "tcp/127.0.0.1:0";
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    CHECK(wait_until([&] { return ra->listen_port() != 0; }, 2000));
    const std::uint16_t portA = ra->listen_port();
    CHECK(portA != 0);

    // B：连接端（订阅者）
    yymw::Config cb = yymw::Config::create_default();
    cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb.node_name = "ipc-node-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(portA);
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.create_subscriber("ipc/topic", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);
    auto pub = A.create_publisher("ipc/topic");
    CHECK(pub != nullptr);

    // 等待建连 + B 的订阅通告传播到 A——此时 HELLO 已交换，UDS 对端登记完成
    CHECK(wait_until([&] { return ra->has_remote_subscriber("ipc/topic"); }, 3000));
    // 再等对端把 A 的 UDS 路径也登记好（A 的 HELLO → B on_peer_up）
    std::this_thread::sleep_for(100ms);

    const int N = 40;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("ipc-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(col.m);
        CHECK(col.got.size() >= static_cast<std::size_t>(N));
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

    // =================================================================
    // Part 2：显式 ipc_mode="tcp" 关闭 UDS → 数据可靠送达（TCP 回退，不标注 ipc）
    // =================================================================
    yymw::Config ca2 = yymw::Config::create_default();
    ca2.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca2.node_name = "noipc-node-A";
    ca2.net.ipc_mode = "tcp";
    ca2.listen_endpoint = "tcp/127.0.0.1:0";
    auto beA2 = std::make_unique<yymw::CoreBackend>(ca2);
    yymw::CoreBackend* ra2 = beA2.get();
    yymw::Middleware A2(std::move(beA2));
    CHECK(A2.initialize(ca2));
    CHECK(wait_until([&] { return ra2->listen_port() != 0; }, 2000));
    const std::uint16_t portA2 = ra2->listen_port();
    CHECK(portA2 != 0);

    yymw::Config cb2 = yymw::Config::create_default();
    cb2.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb2.node_name = "noipc-node-B";
    cb2.net.ipc_mode = "tcp";
    cb2.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(portA2);
    auto beB2 = std::make_unique<yymw::CoreBackend>(cb2);
    yymw::Middleware B2(std::move(beB2));
    CHECK(B2.initialize(cb2));

    Collector col2;
    auto sub2 = B2.create_subscriber("ipc/topic2", [&col2](const yymw::Message& m) { col2(m); });
    CHECK(sub2 != nullptr);
    auto pub2 = A2.create_publisher("ipc/topic2");
    CHECK(pub2 != nullptr);

    CHECK(wait_until([&] { return ra2->has_remote_subscriber("ipc/topic2"); }, 3000));
    for (int i = 0; i < N; ++i) {
        CHECK(pub2->publish("noipc-" + std::to_string(i)));
    }
    CHECK(col2.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(col2.m);
        CHECK(col2.got.size() >= static_cast<std::size_t>(N));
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

    std::printf("test_pubsub_ipc_e2e: OK\n");
    return 0;
}
