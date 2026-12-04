// ACL 引擎单测（DESIGN §12）：三维度判定、deny 优先、allow 非空默认拒绝、CIDR/通配。
#include <cstdio>
#include <string>

#include "acl_engine.h"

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

    // ---- 节点名：allow 非空默认拒绝 + deny 优先 + 尾部 * ----
    {
        AclConfig c;
        c.allow_nodes = {"camera-*", "lidar0"};
        c.deny_nodes = {"camera-bad"};
        AclEngine e(c);
        CHECK(e.allow_node("camera-front"));   // 命中 allow 通配
        CHECK(e.allow_node("lidar0"));         // 命中 allow 精确
        CHECK(!e.allow_node("radar1"));        // allow 非空且未命中 → 拒绝
        CHECK(!e.allow_node("camera-bad"));    // deny 优先，即便被 camera-* 覆盖
    }

    // ---- 仅 deny：名单外仍放行 ----
    {
        AclConfig c;
        c.deny_nodes = {"evil"};
        AclEngine e(c);
        CHECK(!e.allow_node("evil"));
        CHECK(e.allow_node("good"));
    }

    // ---- IP / CIDR ----
    {
        CHECK(AclEngine::ip_in_cidr("192.168.1.50", "192.168.1.0/24"));
        CHECK(AclEngine::ip_in_cidr("192.168.1.50", "192.168.1.0/25"));     // 50 < 128
        CHECK(!AclEngine::ip_in_cidr("192.168.1.200", "192.168.1.0/25"));   // 200 >= 128
        CHECK(AclEngine::ip_in_cidr("10.0.0.7", "10.0.0.7"));              // 无 / 视为 /32
        CHECK(!AclEngine::ip_in_cidr("10.0.0.8", "10.0.0.7"));
        CHECK(AclEngine::ip_in_cidr("172.16.5.5", "0.0.0.0/0"));           // 全网
        CHECK(!AclEngine::ip_in_cidr("not-an-ip", "10.0.0.0/8"));
    }
    {
        AclConfig c;
        c.allow_cidrs = {"192.168.42.0/24"};
        c.deny_cidrs = {"192.168.42.99"};
        AclEngine e(c);
        CHECK(e.allow_peer_ip("192.168.42.10"));
        CHECK(!e.allow_peer_ip("10.0.0.1"));        // allow 非空且未命中
        CHECK(!e.allow_peer_ip("192.168.42.99"));   // deny 优先
    }

    // ---- topic：通配表达式 + deny 优先 ----
    {
        AclConfig c;
        c.allow_topics = {"sensor/**"};
        c.deny_topics = {"sensor/secret/**"};
        AclEngine e(c);
        CHECK(e.allow_topic("sensor/temp/1"));
        CHECK(!e.allow_topic("actuator/move"));          // allow 未命中
        CHECK(!e.allow_topic("sensor/secret/key"));      // deny 优先
    }

    // ---- 组合判定：node 与 ip 都过才放行 ----
    {
        AclConfig c;
        c.allow_nodes = {"cam*"};
        c.allow_cidrs = {"192.168.1.0/24"};
        AclEngine e(c);
        CHECK(e.allow_peer("cam1", "192.168.1.5"));
        CHECK(!e.allow_peer("cam1", "10.9.9.9"));
        CHECK(!e.allow_peer("other", "192.168.1.5"));
    }

    std::printf("test_acl: all checks passed\n");
    return 0;
}
