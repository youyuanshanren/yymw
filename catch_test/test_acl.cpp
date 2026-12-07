// ACL 引擎单测（DESIGN §12）：三维度判定、deny 优先、allow 非空默认拒绝、CIDR/通配。
#include <string>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "acl_engine.h"

using yymw::core::AclEngine;
using yymw::AclConfig;

TEST_CASE( "acl: empty config allows everything" )
{
    AclEngine e;
    CHECK( e.empty() );
    CHECK( e.allowNode( "anything" ) );
    CHECK( e.allowPeerIp( "10.0.0.1" ) );
    CHECK( e.allowTopic( "a/b/c" ) );
}

TEST_CASE( "acl: node name allow/deny with wildcard and deny-priority" )
{
    AclConfig c;
    c.allow_nodes = {"camera-*", "lidar0"};
    c.deny_nodes = {"camera-bad"};
    AclEngine e(c);
    CHECK( e.allowNode( "camera-front" ) );  // 命中 allow 通配
    CHECK( e.allowNode( "lidar0" ) );        // 命中 allow 精确
    CHECK( !e.allowNode( "radar1" ) );      // allow 非空且未命中 → 拒绝
    CHECK( !e.allowNode( "camera-bad" ) );  // deny 优先，即便被 camera-* 覆盖
}

TEST_CASE( "acl: deny-only still allows non-listed" )
{
    AclConfig c;
    c.deny_nodes = {"evil"};
    AclEngine e(c);
    CHECK( !e.allowNode( "evil" ) );
    CHECK( e.allowNode( "good" ) );
}

TEST_CASE( "acl: ip / cidr matching" )
{
    CHECK( AclEngine::ipInCidr( "192.168.1.50", "192.168.1.0/24" ) );
    CHECK( AclEngine::ipInCidr( "192.168.1.50", "192.168.1.0/25" ) );    // 50 < 128
    CHECK( !AclEngine::ipInCidr( "192.168.1.200", "192.168.1.0/25" ) );  // 200 >= 128
    CHECK( AclEngine::ipInCidr( "10.0.0.7", "10.0.0.7" ) );              // 无 / 视为 /32
    CHECK( !AclEngine::ipInCidr( "10.0.0.8", "10.0.0.7" ) );
    CHECK( AclEngine::ipInCidr( "172.16.5.5", "0.0.0.0/0" ) );           // 全网
    CHECK( !AclEngine::ipInCidr( "not-an-ip", "10.0.0.0/8" ) );

    AclConfig c;
    c.allow_cidrs = {"192.168.42.0/24"};
    c.deny_cidrs = {"192.168.42.99"};
    AclEngine e(c);
    CHECK( e.allowPeerIp( "192.168.42.10" ) );
    CHECK( !e.allowPeerIp( "10.0.0.1" ) );       // allow 非空且未命中
    CHECK( !e.allowPeerIp( "192.168.42.99" ) );  // deny 优先
}

TEST_CASE( "acl: topic wildcard + deny priority" )
{
    AclConfig c;
    c.allow_topics = {"sensor/**"};
    c.deny_topics = {"sensor/secret/**"};
    AclEngine e(c);
    CHECK( e.allowTopic( "sensor/temp/1" ) );
    CHECK( !e.allowTopic( "actuator/move" ) );       // allow 未命中
    CHECK( !e.allowTopic( "sensor/secret/key" ) );   // deny 优先
}

TEST_CASE( "acl: combined node + ip must both pass" )
{
    AclConfig c;
    c.allow_nodes = {"cam*"};
    c.allow_cidrs = {"192.168.1.0/24"};
    AclEngine e(c);
    CHECK( e.allowPeer( "cam1", "192.168.1.5" ) );
    CHECK( !e.allowPeer( "cam1", "10.9.9.9" ) );
    CHECK( !e.allowPeer( "other", "192.168.1.5" ) );
}
