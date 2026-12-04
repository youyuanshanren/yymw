// =============================================================================
// acl_demo — ACL 白/黑名单（DESIGN §12）：
//   Part1：AclEngine 判定原语（三维度、deny 优先、allow 非空默认拒绝）；
//   Part2：运行时接入（发布层 / 订阅层 / RPC）——deny topic 发布返回 false、
//          本地订阅创建返回 nullptr、deny service 注册返回 nullptr。
//   连接层/发现层（节点名/IP）见 tests/test_acl_runtime.cpp。
// =============================================================================
#include <cstdio>
#include <memory>
#include <string>

#include "acl_engine.h"  // 内部头：AclEngine（tests 同样方式引用）
#include "yymw/middleware.h"
#include "yymw/message.h"
#include "yymw/publisher.h"
#include "yymw/rpc_server.h"
#include "yymw/subscriber.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using yymw::core::AclEngine;
using yymw::AclConfig;

int main()
{
    // ---- 空配置：全放行 ----
    {
        AclEngine e;
        CHECK(e.empty());
        CHECK(e.allow_node("anything"));
        CHECK(e.allow_peer_ip("10.0.0.1"));
        CHECK(e.allow_topic("a/b/c"));
    }

    // ---- 节点名维度：allow 非空默认拒绝 + deny 优先 + 尾部 * 通配 ----
    {
        AclConfig c;
        c.allow_nodes = {"camera-*", "display-0"};
        c.deny_nodes = {"camera-bad"};
        AclEngine e(c);
        CHECK(e.allow_node("camera-front"));  // 命中 allow 通配
        CHECK(e.allow_node("display-0"));     // 命中精确
        CHECK(!e.allow_node("radar1"));       // allow 非空且未命中 → 拒绝
        CHECK(!e.allow_node("camera-bad"));   // deny 优先于 allow 通配
    }

    // ---- 仅 deny：名单外仍放行 ----
    {
        AclConfig c;
        c.deny_nodes = {"evil"};
        AclEngine e(c);
        CHECK(!e.allow_node("evil"));
        CHECK(e.allow_node("good"));
    }

    // ---- IP / CIDR 维度 ----
    CHECK(AclEngine::ip_in_cidr("192.168.42.50", "192.168.42.0/24"));
    CHECK(AclEngine::ip_in_cidr("192.168.42.50", "192.168.42.0/25"));    // 50 < 128
    CHECK(!AclEngine::ip_in_cidr("192.168.42.200", "192.168.42.0/25"));  // 200 >= 128
    CHECK(AclEngine::ip_in_cidr("10.0.0.7", "10.0.0.7"));                // 无 / 视为 /32
    CHECK(AclEngine::ip_in_cidr("172.16.5.5", "0.0.0.0/0"));             // 全网
    {
        AclConfig c;
        c.allow_cidrs = {"192.168.42.0/24"};
        c.deny_cidrs = {"192.168.42.99"};
        AclEngine e(c);
        CHECK(e.allow_peer_ip("192.168.42.10"));
        CHECK(!e.allow_peer_ip("10.0.0.1"));       // allow 未命中
        CHECK(!e.allow_peer_ip("192.168.42.99"));  // deny 优先
    }

    // ---- topic 维度：通配表达式 + deny 优先 ----
    {
        AclConfig c;
        c.allow_topics = {"sensor/**"};
        c.deny_topics = {"sensor/secret/**"};
        AclEngine e(c);
        CHECK(e.allow_topic("sensor/temp/1"));
        CHECK(e.allow_topic("sensor/temp/nested/2"));  // ** 任意层
        CHECK(!e.allow_topic("actuator/move"));        // allow 未命中
        CHECK(!e.allow_topic("sensor/secret/key"));    // deny 优先
    }

    // =================================================================
    // Part2：运行时接入（Middleware 公开 API，同进程即可观察）
    // =================================================================
    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "acl-runtime";
    cfg.acl.deny_topics = {"secret/**"};
    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));

    // 订阅层：deny pattern → create_subscriber 返回 nullptr
    CHECK(mw->create_subscriber("secret/**", [](const yymw::Message&) {}) == nullptr);
    CHECK(mw->create_subscriber("open/**", [](const yymw::Message&) {}) != nullptr);

    // 发布层：deny topic → publish 返回 false；allow topic → true
    auto pub_bad = mw->create_publisher("secret/key");
    auto pub_ok = mw->create_publisher("open/evt");
    CHECK(pub_bad != nullptr && pub_ok != nullptr);
    CHECK(!pub_bad->publish("denied"));
    CHECK(pub_ok->publish("allowed"));

    // RPC：deny service → create_rpc_server 返回 nullptr
    CHECK(mw->create_rpc_server("secret/api", [](const std::string& r) { return r; }) == nullptr);
    CHECK(mw->create_rpc_server("open/api", [](const std::string& r) { return r; }) != nullptr);

    pub_bad->shutdown();
    pub_ok->shutdown();
    mw->shutdown();

    std::printf("acl_demo: PASS\n");
    return 0;
}
