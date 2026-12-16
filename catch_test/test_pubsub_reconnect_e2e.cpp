// 静态连接断线重连 e2e（DESIGN §6.2）：connect_endpoint 为持久重连目标，
// 对端崩溃/关闭后由 dropPeer 自动带退避重拨（200ms→2s 封顶，直至 shutdown），
// 重连后 HELLO 握手自动重放订阅（§13.3），无需应用干预、无需开启 discovery。
//
// 流程：A1 占端口 P → 关闭（模拟崩溃）→ B 以 connect_endpoint=P 启动并订阅
//（此时对端不在线，连接在后台持续重试）→ A2 在端口 P 重新上线 → B 自动重连、
// 重放订阅 → A2 发布，B 收齐全部消息。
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
}  // namespace

TEST_CASE( "pubsub reconnect e2e: static reconnect after peer crash" )
{
    // 1) A1 占住端口 P 后关闭（模拟发布端崩溃，端口释放）
    std::uint16_t port = 0;
    {
        yymw::Config c = yymw::Config::createDefault();
        c.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        c.node_name = "rc-node-A1";
        c.net.ipc_mode = "tcp";  // 本用例专测 TCP 静态重连
        c.listen_endpoint = "tcp/127.0.0.1:0";
        auto be = std::make_unique<yymw::CoreBackend>(c);
        yymw::CoreBackend* raw = be.get();
        yymw::Middleware A1(std::move(be));
        CHECK(A1.initialize(c));
        CHECK(wait_until([&] { return raw->listenPort() != 0; }, 2000));
        port = raw->listenPort();
        CHECK(port != 0);
        A1.shutdown();  // FIN → 存活方立即判死
    }

    // 2) B 以静态 connect_endpoint 启动并订阅：对端不在线，连接后台持续重试
    //   （persistent 目标：重试无上限，A2 上线后自动接通）
    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb.node_name = "rc-node-B";
    cb.net.ipc_mode = "tcp";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(port);
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.createSubscriber("rc/topic", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);
    std::this_thread::sleep_for(100ms);  // 让 B 的重连线程先空转几拍（背对背退避）

    // 3) A2 在同一端口重新上线（模拟崩溃重启）
    yymw::Config ca2 = yymw::Config::createDefault();
    ca2.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca2.node_name = "rc-node-A2";
    ca2.net.ipc_mode = "tcp";
    ca2.listen_endpoint = "tcp/127.0.0.1:" + std::to_string(port);
    auto beA2 = std::make_unique<yymw::CoreBackend>(ca2);
    yymw::CoreBackend* ra2 = beA2.get();
    yymw::Middleware A2(std::move(beA2));
    CHECK(A2.initialize(ca2));
    CHECK(wait_until([&] { return ra2->listenPort() != 0; }, 2000));
    CHECK(ra2->listenPort() == port);

    // 4) B 自动重连 + 重放订阅 → A2 侧可见远端订阅
    CHECK(wait_until([&] { return ra2->hasRemoteSubscriber("rc/topic"); }, 5000));

    // 5) A2 发布，B 收齐（内容+顺序）
    auto pub = A2.createPublisher("rc/topic");
    CHECK(pub != nullptr);
    const int N = 20;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("rc-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
    {
        std::lock_guard<std::mutex> lk(col.m);
        // REQUIRE：size 不足时中止本用例，防 got[] 越界（UB，mingw 下崩溃）
        REQUIRE(col.got.size() >= static_cast<std::size_t>(N));
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(i)] == "rc-" + std::to_string(i));
        }
    }

    sub->shutdown();
    pub->shutdown();
    B.shutdown();
    A2.shutdown();
}
