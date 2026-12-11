// M4 自动发现 e2e（DESIGN §9.1/§13.4）：验证
//   1) beacon 显式小端编解码往返 + magic 校验；
//   2) 静态单播 peer 双向发现（迟加入自动组网）、字段/metadata 透传、snapshot 排除自身；
//   3) 优雅下线 leave → on_lost("leave")；
//   4) 对端静默 → 租约超时 on_lost("lease_timeout")。
// 全程用单播（mcast_group 非组播地址 → udpOpen）以规避 CI 组播路由依赖，确定性强。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "common.h"
#include "discovery_manager.h"
#include "frame_codec.h"
#include "node_context.h"
#include "pal/pal_socket.h"
#include "yymw/config.h"

using namespace yymw;
using namespace yymw::core;

static const char* kUuidA32 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char* kUuidD32 = "deadbeefdeadbeefdeadbeefdeadbeef";

TEST_CASE( "discovery: beacon encode/decode round-trip and magic validation" )
{
    Config cfg = Config::createDefault();

    std::string s =
        DiscoveryManager::encodeBeacon(kUuidA32, "node-1", "hostX", 7001, 7002, 7, "meta=1", false);
    DiscoveryManager::Beacon b;
    CHECK(DiscoveryManager::decodeBeacon(s.data(), s.size(), b));
    CHECK(b.uuid_hex == kUuidA32);
    CHECK(b.name == "node-1");
    CHECK(b.host_id == "hostX");
    CHECK(b.ctrl_port == 7001);
    CHECK(b.udp_port == 7002);
    CHECK(b.caps == 7);
    CHECK(b.metadata == "meta=1");
    CHECK(!b.leave);

    std::string s2 = DiscoveryManager::encodeBeacon(kUuidA32, "n", "h", 1, 2, 0, "", true);
    DiscoveryManager::Beacon b2;
    CHECK(DiscoveryManager::decodeBeacon(s2.data(), s2.size(), b2));
    CHECK(b2.leave);

    // 坏 magic / 太短 → 拒绝
    DiscoveryManager::Beacon b3;
    CHECK(!DiscoveryManager::decodeBeacon("XYZ12345", 8, b3));
    CHECK(!DiscoveryManager::decodeBeacon("YM", 2, b3));
}

TEST_CASE( "discovery: static unicast peer bidirectional discovery" )
{
    Config cfg = Config::createDefault();

    NodeContext ctxA, ctxB;
    ctxA.init(cfg);
    ctxB.init(cfg);
    CHECK(ctxA.uuid_hex != ctxB.uuid_hex);
    ctxA.tcp_port = 6601;
    ctxA.udp_port = 6611;
    ctxA.caps = kCapShm;
    ctxB.tcp_port = 6602;
    ctxB.udp_port = 6612;
    ctxB.caps = kCapShm | kCapMcast;

    DiscoveryManager A(ctxA), B(ctxB);
    std::atomic<int> aSawB{0};
    std::atomic<int> bSawA{0};
    std::string aSawB_meta;
    std::uint32_t aSawB_caps = 0;
    std::uint16_t aSawB_port = 0;

    DiscoveryOptions oa;
    oa.enabled = true;
    oa.mcast_group = "0.0.0.0";  // 非组播 → 单播 socket
    oa.mcast_port = 47601;
    oa.beacon_ms = 60;
    oa.lease_ms = 800;
    oa.unicast_peers = {"127.0.0.1:47602"};
    DiscoveryOptions ob;
    ob.enabled = true;
    ob.mcast_group = "0.0.0.0";
    ob.mcast_port = 47602;
    ob.beacon_ms = 60;
    ob.lease_ms = 800;
    ob.unicast_peers = {"127.0.0.1:47601"};

    A.setCallbacks(
        [&](const DiscoveredNode& n) {
            if (n.uuid_hex == ctxB.uuid_hex) {
                aSawB_meta = n.metadata;
                aSawB_caps = n.caps;
                aSawB_port = n.ctrl_port;
                aSawB.fetch_add(1);
            }
        },
        nullptr);
    B.setCallbacks(
        [&](const DiscoveredNode& n) {
            if (n.uuid_hex == ctxA.uuid_hex) {
                bSawA.fetch_add(1);
            }
        },
        nullptr);
    A.setSelfMetadata("A-meta");
    B.setSelfMetadata("B-meta");

    CHECK(A.start(oa));
    CHECK(B.start(ob));

    bool ok = false;
    for (int i = 0; i < 200 && !ok; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ok = aSawB.load() > 0 && bSawA.load() > 0;
    }
    CHECK(ok);  // 双向发现
    CHECK(aSawB_meta == "B-meta");
    CHECK(aSawB_caps == (kCapShm | kCapMcast));
    CHECK(aSawB_port == 6602);  // 对端通告的 TCP 控制面端口

    // snapshot 排除自身、含对端
    {
        auto snap = A.snapshot();
        bool found = false;
        for (auto& n : snap) {
            if (n.uuid_hex == ctxA.uuid_hex) {
                found = false;  // 不应含自身
                break;
            }
            if (n.uuid_hex == ctxB.uuid_hex) {
                found = true;
            }
        }
        CHECK(found);
    }

    // 优雅下线 → leave 通知
    std::atomic<int> bLostLeave{0};
    B.setCallbacks(
        [](const DiscoveredNode&) {},
        [&](const std::string& u, const std::string& r) {
            if (u == ctxA.uuid_hex && r == "leave") {
                bLostLeave.fetch_add(1);
            }
        });
    A.stop();
    ok = false;
    for (int i = 0; i < 200 && !ok; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ok = bLostLeave.load() > 0;
    }
    CHECK(ok);  // leave beacon 触发对端判下线
    B.stop();
}

TEST_CASE( "discovery: silent peer lease timeout detection" )
{
    Config cfg = Config::createDefault();

    NodeContext ctxC;
    ctxC.init(cfg);
    DiscoveryManager C(ctxC);
    std::atomic<int> cDisc{0};
    std::atomic<int> cLost{0};
    std::string cReason;
    DiscoveryOptions oc;
    oc.enabled = true;
    oc.mcast_group = "0.0.0.0";
    oc.mcast_port = 47603;
    oc.beacon_ms = 60;
    oc.lease_ms = 300;
    C.setCallbacks(
        [&](const DiscoveredNode& n) {
            if (n.uuid_hex == kUuidD32) {
                cDisc.fetch_add(1);
            }
        },
        [&](const std::string& u, const std::string& r) {
            if (u == kUuidD32) {
                cReason = r;
                cLost.fetch_add(1);
            }
        });
    CHECK(C.start(oc));

    // 一次性 raw socket 模拟对端 D：发一条 announce 后彻底静默（不触发 leave 分支）。
    int sfd = pal::udpOpen("127.0.0.1", 0, false, nullptr);
    CHECK(sfd >= 0);
    std::string fake =
        DiscoveryManager::encodeBeacon(kUuidD32, "D", "hostD", 5000, 5001, 0, "", false);
    CHECK(pal::udpSendto(sfd, "127.0.0.1", 47603, fake.data(), fake.size()));

    bool ok = false;
    for (int i = 0; i < 100 && !ok; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ok = cDisc.load() > 0;
    }
    CHECK(ok);  // 先发现 D

    ok = false;
    for (int i = 0; i < 200 && !ok; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ok = cLost.load() > 0;
    }
    CHECK(ok);
    CHECK(cReason == "lease_timeout");  // 超租约判死（非 leave）

    pal::closeFd(sfd);
    C.stop();
}

// beacon v2 / HELLO 的 system_id 可选尾字段（DESIGN §18）：新字段往返正确，
// 旧格式帧（无尾字段）解码不受影响、字段为空——保证 router 与旧版本节点
// 混合部署时发现/握手链路不破坏。
TEST_CASE( "discovery: system_id trailing field backward compatibility" )
{
    // 新编码带 system_id + kCapRouter
    std::string s = DiscoveryManager::encodeBeacon(
        kUuidA32, "n", "h", 1, 2, 16 /*kCapRouter*/, "m", false, {}, "sysA" );
    DiscoveryManager::Beacon b;
    REQUIRE( DiscoveryManager::decodeBeacon( s.data(), s.size(), b ) );
    CHECK( b.system_id == "sysA" );
    CHECK( b.caps == 16u );
    CHECK( b.metadata == "m" );

    // 旧编码（默认不发 system_id）：解码成功、字段为空
    std::string oldBeacon = DiscoveryManager::encodeBeacon(
        kUuidA32, "n", "h", 1, 2, 0, "m", false );
    DiscoveryManager::Beacon b2;
    REQUIRE( DiscoveryManager::decodeBeacon( oldBeacon.data(), oldBeacon.size(), b2 ) );
    CHECK( b2.system_id.empty() );
    CHECK( b2.metadata == "m" );

    // HELLO 尾字段同理
    std::string h = encodeHello( "nm", kUuidA32, "hostH", 16,
                                 "tcp/1.2.3.4:7447", "udp/1.2.3.4:5000",
                                 "ipc/@x", "sysZ" );
    HelloInfo hi;
    REQUIRE( decodeHello( h, hi ) );
    CHECK( hi.system_id == "sysZ" );
    CHECK( hi.ipc_endpoint == "ipc/@x" );

    std::string h0 = encodeHello( "nm", kUuidA32, "hostH", 0, "tcp/1.2.3.4:7447" );
    HelloInfo hi0;
    REQUIRE( decodeHello( h0, hi0 ) );
    CHECK( hi0.system_id.empty() );
}
