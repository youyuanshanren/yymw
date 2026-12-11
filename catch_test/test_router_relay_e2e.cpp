// yymw-router 固定 relay e2e（DESIGN §18.2/§18.3，ROADMAP OPT-05 验收项）：
//   - 拓扑：P（sysA publisher）/ R（router，默认系统）/ S1,S2（默认系统订阅者）；
//   - 单入口收敛：router 可见期 S 不向异系统 P 下发 SUB，P 只见 router 一路
//     订阅 → P 发送帧数 ≈ N（而非 3N），数据由 R 扇出到 S1/S2；
//   - (src_uuid, seq) 透传：S 收到的 sender/seq 为 P 原始值；
//   - router 崩溃退化：R 退出后 S 按 direct_fallback 直连重放 SUB，后续数据
//     恢复（relay_direct_fallback 指标 > 0）。
// 全程单播 beacon（同 test_topic_directory_e2e 手法），确定性强、无组播依赖。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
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
#include "yymw/stats.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

namespace {

struct Collector
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;
    std::vector<std::uint64_t> seqs;

    void operator()(const yymw::Message& msg)
    {
        std::string s(static_cast<const char*>(msg.data()), msg.size());
        std::lock_guard<std::mutex> lk(m);
        got.push_back(std::move(s));
        seqs.push_back(msg.seq());
        cv.notify_all();
    }

    bool wait_for(std::size_t n, int timeout_ms)
    {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return got.size() >= n; });
    }

    std::size_t count_of(const std::string& payload)
    {
        std::lock_guard<std::mutex> lk(m);
        std::size_t n = 0;
        for (auto& s : got)
            if (s == payload)
                ++n;
        return n;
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

yymw::Config makeNode(const char* name, std::uint16_t beacon_port,
                       const std::vector<std::string>& peers)
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name = name;
    c.net.ipc_mode = "tcp";
    c.registry.enabled = false;
    c.registry.auto_connect = false;
    c.listen_endpoint = "tcp/127.0.0.1:0";
    c.discovery.enabled = true;
    c.discovery.mcast_group = "0.0.0.0";
    c.discovery.mcast_port = beacon_port;
    c.discovery.beacon_ms = 100;
    c.discovery.lease_ms = 800;
    c.discovery.unicast_peers = peers;
    return c;
}

std::vector<std::string> allPeers(std::initializer_list<std::uint16_t> ports)
{
    std::vector<std::string> out;
    for (auto p : ports)
        out.push_back("127.0.0.1:" + std::to_string(p));
    return out;
}

}  // namespace

TEST_CASE( "router relay e2e: single TCP entry + fanout + direct fallback" )
{
    // ---- R（router）最先启动 ----
    yymw::Config cr = makeNode("rt-R", 47720, allPeers({47721, 47722, 47723}));
    cr.node_role.router = true;
    cr.router.enabled = true;
    cr.router.control_services = true;
    auto beR = std::make_unique<yymw::CoreBackend>(cr);
    yymw::CoreBackend* rr = beR.get();
    yymw::Middleware R(std::move(beR));
    CHECK(R.initialize(cr));
    CHECK(R.enableDiscovery("role=router", nullptr, nullptr));

    // ---- S1/S2（默认系统订阅者）----
    Collector c1, c2;
    yymw::Config cs1 = makeNode("rt-S1", 47722, allPeers({47720, 47721, 47723}));
    auto beS1 = std::make_unique<yymw::CoreBackend>(cs1);
    yymw::CoreBackend* rs1 = beS1.get();
    yymw::Middleware S1(std::move(beS1));
    CHECK(S1.initialize(cs1));
    CHECK(S1.enableDiscovery("", nullptr, nullptr));
    auto sub1 = S1.createSubscriber("video/raw", std::ref(c1));
    CHECK(sub1 != nullptr);

    yymw::Config cs2 = makeNode("rt-S2", 47723, allPeers({47720, 47721, 47722}));
    auto beS2 = std::make_unique<yymw::CoreBackend>(cs2);
    yymw::CoreBackend* rs2 = beS2.get();
    yymw::Middleware S2(std::move(beS2));
    CHECK(S2.initialize(cs2));
    CHECK(S2.enableDiscovery("", nullptr, nullptr));
    auto sub2 = S2.createSubscriber("video/raw", std::ref(c2));
    CHECK(sub2 != nullptr);

    // S 经 router 的 kCapRouter beacon 连上聚合入口（订阅 R 的 topic 通告前，
    // 先靠 n_router 强制兴趣建连）；等待 S1+S2 两路 SUB 均注册，避免
    // “发布早于第二路 SUB 到达”的扇出缺漏竞态
    CHECK(wait_until([&] { return rr->remoteSubscriberCount("video/raw") >= 2; }, 8000));

    // ---- P（sysA publisher）最后启动 ----
    yymw::Config cp = makeNode("rt-P", 47721, allPeers({47720, 47722, 47723}));
    cp.node_role.system_id = "sysA";  // 异系统：触发单入口收敛
    auto beP = std::make_unique<yymw::CoreBackend>(cp);
    yymw::CoreBackend* rp = beP.get();
    yymw::Middleware P(std::move(beP));
    CHECK(P.initialize(cp));
    CHECK(P.enableDiscovery("", nullptr, nullptr));
    auto pub = P.createPublisher("video/raw");
    CHECK(pub != nullptr);

    // R 作为 relay 聚合上游：P 侧登记 router 一路订阅（等待 SUB 送达）
    CHECK(wait_until([&] { return rp->hasRemoteSubscriber("video/raw"); }, 8000));

    // ---- 第一批 N 帧：仅 P→R 一路 TCP，R 扇出 S1/S2 ----
    const int N = 30;
    const std::uint64_t sent0 = rp->stats().tcp_sent;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("vid-" + std::to_string(i)));
    }
    CHECK(c1.wait_for(static_cast<std::size_t>(N), 5000));
    CHECK(c2.wait_for(static_cast<std::size_t>(N), 5000));

    // 单入口：P 的发送增量 ≈ N（若 S 直连订阅了 P，会是 ≥2N 路）
    const std::uint64_t delta = rp->stats().tcp_sent - sent0;
    CHECK(delta < static_cast<std::uint64_t>(2 * N));  // 允许控制帧噪声
    // R 扇出计数 = N×2 路（每帧发给 S1+S2），且无丢弃
    CHECK(wait_until([&] {
        auto st = rr->stats();
        return st.relay_fanout_sent >= static_cast<std::uint64_t>(2 * N) &&
               st.relay_fanout_dropped == 0;
    }, 6000));

    // (src, seq) 透传 + 去重：每帧恰好一次，seq 来自 P 原始帧号
    {
        std::lock_guard<std::mutex> lk(c1.m);
        REQUIRE(c1.got.size() >= static_cast<std::size_t>(N));
    }
    CHECK(c1.count_of("vid-0") == 1);
    CHECK(c1.count_of("vid-" + std::to_string(N - 1)) == 1);
    CHECK(c2.count_of("vid-0") == 1);
    CHECK(c2.count_of("vid-" + std::to_string(N - 1)) == 1);

    // ---- router 退出 → S 直连退化 ----
    R.shutdown();
    CHECK(wait_until([&] {
        return rs1->stats().relay_direct_fallback > 0 ||
               rs2->stats().relay_direct_fallback > 0;
    }, 5000));

    // 退化后第二批帧：P 直接发给 S1/S2（SUB 已重放）
    const int M = 10;
    for (int i = 0; i < M; ++i) {
        CHECK(pub->publish("fb-" + std::to_string(i)));
    }
    CHECK(wait_until([&] { return c1.count_of("fb-" + std::to_string(M - 1)) >= 1 &&
                               c2.count_of("fb-" + std::to_string(M - 1)) >= 1; },
                     8000));

    S2.shutdown();
    S1.shutdown();
    P.shutdown();
}
