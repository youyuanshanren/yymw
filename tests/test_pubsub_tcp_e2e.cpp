// M1 e2e：自研 core 后端的 pub/sub 闭环验证。
//   Part 1  同进程 pub/sub（本机投递，精确送达、无重复）
//   Part 2  跨节点 TCP loopback pub/sub（两个 Middleware，顺序 + 精确送达）
//   Part 3  去重窗口原语（多发去重的底层保证，DESIGN §5.4）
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
#include "backend/core/dedup_window.h"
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
// 收集器：计数 + 保存载荷，达到期望数量时唤醒等待方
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
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return got.size() >= n; });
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
    // Part 1：同进程 pub/sub
    // =================================================================
    {
        yymw::Config cfg = yymw::Config::create_default();
        cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cfg.node_name = "proc-self";

        auto be = std::make_unique<yymw::CoreBackend>(cfg);
        yymw::Middleware mw(std::move(be));
        CHECK(mw.initialize(cfg));
        CHECK(std::string(mw.backend_name()) == "core");

        Collector col;
        auto sub = mw.create_subscriber("test/echo",
                                        [&col](const yymw::Message& m) { col(m); });
        CHECK(sub != nullptr);
        auto pub = mw.create_publisher("test/echo");
        CHECK(pub != nullptr);

        const int N = 50;
        for (int i = 0; i < N; ++i) {
            CHECK(pub->publish("m" + std::to_string(i)));
        }
        CHECK(col.wait_for(static_cast<std::size_t>(N), 2000));
        {
            std::lock_guard<std::mutex> lk(col.m);
            CHECK(col.got.size() == static_cast<std::size_t>(N));  // 精确送达，无重复
            for (int i = 0; i < N; ++i) {
                CHECK(col.got[static_cast<std::size_t>(i)] == "m" + std::to_string(i));
            }
        }
        sub->shutdown();
        pub->shutdown();
        mw.shutdown();
    }

    // =================================================================
    // Part 2：跨节点 TCP loopback
    // =================================================================
    {
        // A：监听端（发布者）
        yymw::Config ca = yymw::Config::create_default();
        ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        ca.node_name = "node-A";
        ca.net.ipc_mode = "tcp";  // 本用例专测 TCP 回环路径，关闭同机 UDS 通道
        ca.listen_endpoint = "tcp/127.0.0.1:0";  // 内核分配临时端口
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
        cb.node_name = "node-B";
        cb.net.ipc_mode = "tcp";  // 与 A 一致，关闭同机 UDS 通道
        cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(portA);
        auto beB = std::make_unique<yymw::CoreBackend>(cb);
        yymw::CoreBackend* rb = beB.get();
        yymw::Middleware B(std::move(beB));
        CHECK(B.initialize(cb));

        Collector col;
        auto sub = B.create_subscriber("net/topic",
                                       [&col](const yymw::Message& m) { col(m); });
        CHECK(sub != nullptr);
        auto pub = A.create_publisher("net/topic");
        CHECK(pub != nullptr);

        // 等待建连 + B 的订阅通告传播到 A（SUB 帧）
        CHECK(wait_until([&] { return ra->has_remote_subscriber("net/topic"); }, 3000));

        const int N = 30;
        for (int i = 0; i < N; ++i) {
            CHECK(pub->publish("net-" + std::to_string(i)));
        }
        CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
        {
            std::lock_guard<std::mutex> lk(col.m);
            CHECK(col.got.size() == static_cast<std::size_t>(N));  // 精确送达
            for (int i = 0; i < N; ++i) {
                CHECK(col.got[static_cast<std::size_t>(i)] == "net-" + std::to_string(i));  // 顺序
            }
        }

        // 统计可见性
        yymw::NodeStats sa = ra->stats();
        CHECK(sa.peers_connected >= 1);
        CHECK(sa.tcp_sent >= static_cast<std::uint64_t>(N));
        yymw::NodeStats sb = rb->stats();
        CHECK(sb.tcp_recv >= static_cast<std::uint64_t>(N));

        sub->shutdown();
        pub->shutdown();
        B.shutdown();
        A.shutdown();
    }

    // =================================================================
    // Part 3：去重窗口原语
    // =================================================================
    {
        yymw::core::DedupWindow dw(1024);
        CHECK(!dw.seen("node-x", 5));  // 首次
        CHECK(dw.seen("node-x", 5));    // 重复
        CHECK(!dw.seen("node-x", 6));  // 前进
        CHECK(dw.seen("node-x", 5));    // 回退到窗口内旧序号 → 判重复
        CHECK(!dw.seen("node-y", 5));   // 不同源独立
        dw.forget("node-x");
        CHECK(!dw.seen("node-x", 5));   // 遗忘后重新接受
    }

    std::printf("test_pubsub_tcp_e2e: OK\n");
    return 0;
}
