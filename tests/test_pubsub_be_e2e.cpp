// M2 e2e：CoreBackend 级 BestEffort 通道选择验证（DESIGN §5.4/§5.5）。
//   两个 Middleware 经 TCP 建连交换 HELLO（含 UDP 通告端点）+ SUB，
//   发布者将主题 QoS 置为 BestEffort → Router 选数据报通道，DATA 走 UDP 送达，
//   接收端从 UDP sink 进入 Router.on_data 去重投递。断言：
//     - 订阅者收齐 N 条且内容/顺序正确；
//     - 消息 transport 标注为 "udp"（证明确走了数据报通道，而非 TCP 回退）；
//     - 发布者 stats().udp_sent ≥ N、订阅者 stats().udp_recv ≥ N。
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
#include "yymw/qos.h"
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
    // A：监听端（发布者），全局默认 QoS 置 BestEffort → DATA 走 UDP
    yymw::Config ca = yymw::Config::create_default();
    ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca.node_name = "be-node-A";
    ca.listen_endpoint = "tcp/127.0.0.1:0";
    ca.qos_default.reliability = yymw::Reliability::BestEffort;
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
    cb.node_name = "be-node-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(portA);
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.create_subscriber("be/topic", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);
    auto pub = A.create_publisher("be/topic");
    CHECK(pub != nullptr);

    // 等待建连 + B 的订阅通告传播到 A（SUB 帧）——此时 HELLO 已交换，UDP 对端登记完成
    CHECK(wait_until([&] { return ra->has_remote_subscriber("be/topic"); }, 3000));

    const int N = 40;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("be-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(col.m);
        CHECK(col.got.size() >= static_cast<std::size_t>(N));
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(i)] == "be-" + std::to_string(i));  // 顺序+内容
            CHECK(col.transports[static_cast<std::size_t>(i)] ==
                  "udp");  // BestEffort 经数据报通道送达
        }
    }

    // 指标可见性：UDP 计数应覆盖数据帧
    yymw::NodeStats sa = ra->stats();
    CHECK(sa.peers_connected >= 1);
    CHECK(sa.udp_sent >= static_cast<std::uint64_t>(N));
    yymw::NodeStats sb = rb->stats();
    CHECK(sb.udp_recv >= static_cast<std::uint64_t>(N));

    sub->shutdown();
    pub->shutdown();
    B.shutdown();
    A.shutdown();

    std::printf("test_pubsub_be_e2e: OK\n");
    return 0;
}
