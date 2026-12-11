// yymw-router 链式拓扑 e2e（DESIGN §9.5 discovery.scope=local / §18.7
// router.peers 静态互联）：
//   - 拓扑：PA（sysA publisher）→ RA（sysA router）→ RB（sysB router）→
//     SB（sysB subscriber），全程 discovery.scope=local（无 beacon/组播）；
//   - 同机用两个隔离的注册表段（chain_A / chain_B）模拟两台设备：PA/SB
//     互相不可见，跨设备数据只能经 router 链；
//   - 验证链路：SB 的 SUB 经 RB 聚合 → 静态互联送达 RA → RA 按注册表 pub
//     匹配向 PA 下发聚合 SUB → PA 数据沿链回流（(src,seq) 透传 + 去重，
//     每帧恰好一次）；
//   - 验证注册表 caps 暴露：业务节点经 listAlive().caps 识别 kCapRouter。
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
#include "backend/core/frame_codec.h"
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
    while (std::chrono::steady_clock::now() - t0 <
           std::chrono::milliseconds(timeout_ms)) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

// scope=local 节点：无 beacon（不配 mcast/unicast_peers），同机发现只依赖
// 注册表段 segment（跨"设备"用不同段隔离）。
yymw::Config makeLocalNode(const char* name, const char* segment)
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name = name;
    c.net.ipc_mode = "tcp";
    c.listen_endpoint = "tcp/127.0.0.1:0";
    c.discovery.enabled = true;
    c.discovery.scope = "local";
    c.registry.enabled = true;
    c.registry.auto_connect = true;
    c.registry.segment_name = segment;
    c.registry.heartbeat_ms = 200;
    c.registry.dead_ms = 1000;
    return c;
}

}  // namespace

TEST_CASE( "router chain e2e: scope=local + router.peers static interconnect" )
{
    // ---- RA（sysA router）最先启动，监听固定端口供 RB 静态互联 ----
    yymw::Config cra = makeLocalNode("ch-RA", "yymw_chain_A");
    cra.node_role.system_id = "sysA";
    cra.node_role.router = true;
    cra.router.enabled = true;
    cra.router.control_services = false;
    cra.listen_endpoint = "tcp/127.0.0.1:47740";
    auto beRA = std::make_unique<yymw::CoreBackend>(cra);
    yymw::CoreBackend* rrA = beRA.get();
    yymw::Middleware RA(std::move(beRA));
    CHECK(RA.initialize(cra));
    CHECK(RA.enableDiscovery("", nullptr, nullptr));

    // ---- RB（sysB router）：router.peers 静态互联 RA，无任何 beacon ----
    yymw::Config crb = makeLocalNode("ch-RB", "yymw_chain_B");
    crb.node_role.system_id = "sysB";
    crb.node_role.router = true;
    crb.router.enabled = true;
    crb.router.control_services = false;
    crb.router.peers = { "127.0.0.1:47740" };
    crb.listen_endpoint = "tcp/127.0.0.1:47741";
    auto beRB = std::make_unique<yymw::CoreBackend>(crb);
    yymw::CoreBackend* rrB = beRB.get();
    yymw::Middleware RB(std::move(beRB));
    CHECK(RB.initialize(crb));
    CHECK(RB.enableDiscovery("", nullptr, nullptr));

    // ---- SB（sysB 订阅者）：经注册表 caps 识别 RB 并直连（无 uuid 裁决）----
    Collector cs;
    yymw::Config csb = makeLocalNode("ch-SB", "yymw_chain_B");
    csb.node_role.system_id = "sysB";
    auto beSB = std::make_unique<yymw::CoreBackend>(csb);
    yymw::CoreBackend* rrSB = beSB.get();
    yymw::Middleware SB(std::move(beSB));
    CHECK(SB.initialize(csb));
    CHECK(SB.enableDiscovery("", nullptr, nullptr));
    {
        // 注册表 LocalNodeInfo.caps 暴露：SB 视角内 RB 带 kCapRouter，
        // PA 视角内 RA 带 kCapRouter（PA 未启动前先验 RB 侧）
        bool saw_router_caps = false;
        for (auto& n : rrSB->localNodes()) {
            if ((n.caps & yymw::core::kCapRouter) != 0) {
                saw_router_caps = true;
            }
        }
        CHECK(saw_router_caps);
    }
    auto sub = SB.createSubscriber("video/raw", std::ref(cs));
    CHECK(sub != nullptr);

    // SB → RB SUB 已注册
    CHECK(wait_until([&] { return rrB->remoteSubscriberCount("video/raw") >= 1; },
                     8000));

    // ---- PA（sysA publisher）最后启动：经注册表兴趣匹配发现 RA ----
    yymw::Config cpa = makeLocalNode("ch-PA", "yymw_chain_A");
    cpa.node_role.system_id = "sysA";
    auto bePA = std::make_unique<yymw::CoreBackend>(cpa);
    yymw::CoreBackend* rrPA = bePA.get();
    yymw::Middleware PA(std::move(bePA));
    CHECK(PA.initialize(cpa));
    CHECK(PA.enableDiscovery("", nullptr, nullptr));
    auto pub = PA.createPublisher("video/raw");
    CHECK(pub != nullptr);

    // 链路收敛：SB 的 SUB 沿 RB→RA 送达 PA（RA 按注册表 pub 匹配下发聚合 SUB）
    CHECK(wait_until([&] { return rrPA->hasRemoteSubscriber("video/raw"); },
                     10000));

    // ---- 数据沿链回流：PA→RA→RB→SB，每帧恰好一次 ----
    const int N = 20;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("vid-" + std::to_string(i)));
    }
    CHECK(cs.wait_for(static_cast<std::size_t>(N), 8000));
    CHECK(cs.count_of("vid-0") == 1);
    CHECK(cs.count_of("vid-" + std::to_string(N - 1)) == 1);

    // 两级 relay 均有扇出计数且无丢弃：RA→RB 与 RB→SB
    CHECK(wait_until([&] {
        auto sa = rrA->stats();
        auto sb = rrB->stats();
        return sa.relay_fanout_sent >= static_cast<std::uint64_t>(N) &&
               sb.relay_fanout_sent >= static_cast<std::uint64_t>(N) &&
               sa.relay_fanout_dropped == 0 && sb.relay_fanout_dropped == 0;
    }, 6000));

    // ---- 退订沿链撤回：SB 退订 → RA 聚合集清零 → PA 侧订阅撤回 ----
    sub.reset();
    CHECK(wait_until([&] { return !rrPA->hasRemoteSubscriber("video/raw"); },
                     8000));

    SB.shutdown();
    PA.shutdown();
    RB.shutdown();
    RA.shutdown();
}
