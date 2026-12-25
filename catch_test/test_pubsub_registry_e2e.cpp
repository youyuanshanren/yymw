// 零配置同机 topic 自动建连 e2e（DESIGN_OPT §3.0 / DESIGN §9.2 全局注册表加速视图）。
//
// 不配置任何对端 IP、不开启 discovery：节点把本机 pub/sub 主题写入共享内存全局
// 注册表（全局一张表），各节点周期扫描存活节点的主题集合，pub/sub 匹配成功且
// 未连接 → 自动直连 127.0.0.1:ctrl_port，握手后重放订阅。
//
// 与静态 connect_endpoint 重拨（test_pubsub_reconnect_e2e）不同：发布端崩溃重启
// 后是全新 uuid/新端口，注册表出现新槽 → 扫描自动重建连接，无需任何拓扑配置。
//
// 断言：
//   - 零配置（无 connect_endpoint / 无 discovery）B 订阅 "regcam/#" 收到 A 的
//     "regcam/front" 消息；
//   - A 崩溃（shutdown）→ A2 重启（全新端口）→ 连接自动重建 → B 继续收到数据。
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

    std::size_t size()
    {
        std::lock_guard<std::mutex> lk(m);
        return got.size();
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

// 零配置节点：不配对端 IP、不配监听（auto_listen 兜底）、不开 discovery；
// 独立注册表段名避免与其他并行用例串扰。
yymw::Config makeZeroConfig(const char* name)
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name = name;
    c.net.ipc_mode = "tcp";  // 本用例专测 TCP 控制面自动建连，排除 UDS 变量
    c.registry.segment_name = "yymw_reg_topic_e2e";
    c.registry.heartbeat_ms = 200;  // 加快扫描/心跳，缩短测试时延
    c.registry.dead_ms = 600;
    return c;
}
}  // namespace

TEST_CASE( "pubsub registry e2e: zero-config auto-connect via topic match" )
{
    // B 订阅端先启动（对端不存在，等待扫描自动接通）
    yymw::Config cb = makeZeroConfig("reg-node-B");
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.createSubscriber("regcam/#", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);

    // A 发布端后启动：注册表槽登记 pub_topics=["regcam/front"] → 扫描命中 → 直连
    yymw::Config ca = makeZeroConfig("reg-node-A");
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    auto pub = A.createPublisher("regcam/front");
    CHECK(pub != nullptr);

    // B 的 SUB 经自动建连 + 握手重放到达 A（零 IP、零 discovery）
    CHECK(wait_until([&] { return ra->hasRemoteSubscriber("regcam/front"); }, 8000));

    const int N = 20;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("r1-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
    // 先断言数量再访问 got[]：got 为空时 operator[] 越界是 UB
    //（mingw + Catch Decomposer 双次求值下实测 0xC0000005）
    REQUIRE(col.got.size() >= static_cast<std::size_t>(N));
    {
        std::lock_guard<std::mutex> lk(col.m);
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(i)] == "r1-" + std::to_string(i));
        }
    }
}

TEST_CASE( "pubsub registry e2e: auto-reconnect after publisher crash restart" )
{
    // Part 2：发布端崩溃重启 → 注册表新槽 → 连接自动重建（区别于静态端点重拨）
    // 复用上一用例的 B（订阅仍在），这里独立重建 A→A2 验证自动重建。
    yymw::Config cb = makeZeroConfig("reg-node-B2");
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.createSubscriber("regcam/#", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);

    // A1 启动并发布，随后崩溃
    yymw::Config ca = makeZeroConfig("reg-node-A2");
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    auto pub = A.createPublisher("regcam/front");
    CHECK(pub != nullptr);
    CHECK(wait_until([&] { return ra->hasRemoteSubscriber("regcam/front"); }, 8000));

    const int N = 20;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("r2-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));

    A.shutdown();
    CHECK(wait_until([&] { return !ra->hasRemoteSubscriber("regcam/front"); }, 3000));

    // A2 全新 uuid + 全新临时端口
    yymw::Config ca2 = makeZeroConfig("reg-node-A3");
    auto beA2 = std::make_unique<yymw::CoreBackend>(ca2);
    yymw::CoreBackend* ra2 = beA2.get();
    yymw::Middleware A2(std::move(beA2));
    CHECK(A2.initialize(ca2));
    auto pub2 = A2.createPublisher("regcam/front");
    CHECK(pub2 != nullptr);

    // A2 注册表槽登记后，扫描自动重建连接（B 订阅仍在，重放恢复）
    CHECK(wait_until([&] { return ra2->hasRemoteSubscriber("regcam/front"); }, 8000));
    for (int i = 0; i < N; ++i) {
        CHECK(pub2->publish("r3-" + std::to_string(i)));
    }
    CHECK(wait_until([&] { return col.size() >= static_cast<std::size_t>(2 * N); }, 3000));
    REQUIRE(col.got.size() >= static_cast<std::size_t>(2 * N));
    {
        std::lock_guard<std::mutex> lk(col.m);
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(N + i)] == "r3-" + std::to_string(i));
        }
    }

    sub->shutdown();
    pub->shutdown();
    pub2->shutdown();
    A2.shutdown();
    B.shutdown();
}

TEST_CASE( "pubsub registry e2e: segment survives unrelated node exit" )
{
    // 生命周期回归（BUGFIX_REGISTRY_LIFECYCLE §3）：A 先映射注册表段，B 启动后
    // 退出不得删除段；C 后启动仍必须与 A 落在同一 inode 上并自动建连。
    auto makeCfg = [](const char* name)
    {
        yymw::Config c = makeZeroConfig(name);
        c.registry.segment_name = "yymw_reg_lifecycle_e2e";
        return c;
    };

    yymw::Config ca = makeCfg("reg-life-A");
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));

    Collector col;
    auto sub = A.createSubscriber(
        "reglife/#", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);

    // 无关节点 B 启动并正常退出（修复前 close() 会 unlink 整个段）
    {
        yymw::Config cb = makeCfg("reg-life-B");
        auto beB = std::make_unique<yymw::CoreBackend>(cb);
        yymw::Middleware B(std::move(beB));
        CHECK(B.initialize(cb));
        B.shutdown();
    }

    // C 后启动：若段被删除重建，C 与 A 将映射到不同 inode 而永远互不可见
    yymw::Config cc = makeCfg("reg-life-C");
    auto beC = std::make_unique<yymw::CoreBackend>(cc);
    yymw::CoreBackend* rc = beC.get();
    yymw::Middleware C(std::move(beC));
    CHECK(C.initialize(cc));
    auto pub = C.createPublisher("reglife/front");
    CHECK(pub != nullptr);

    CHECK(wait_until([&] { return rc->hasRemoteSubscriber("reglife/front"); }, 8000));

    const int N = 10;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("life-" + std::to_string(i)));
    }
    CHECK(col.wait_for(static_cast<std::size_t>(N), 3000));
    REQUIRE(col.got.size() >= static_cast<std::size_t>(N));
    {
        std::lock_guard<std::mutex> lk(col.m);
        for (int i = 0; i < N; ++i) {
            CHECK(col.got[static_cast<std::size_t>(i)] == "life-" + std::to_string(i));
        }
    }

    sub->shutdown();
    pub->shutdown();
    C.shutdown();
    A.shutdown();
}
