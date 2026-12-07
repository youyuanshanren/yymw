// M2 配置扩展段解析单测（DESIGN §11.2）：net / qos(default+topics) / acl / registry /
// discovery 扩展字段。写入临时 JSON5 后 load_config_file 验证映射正确。
#include <fstream>
#include <string>
#include <unistd.h>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "yymw/config.h"
#include "yymw/config_loader.h"

TEST_CASE( "config ext: net / registry / discovery fields parsed" )
{
    const std::string path = "/tmp/yymw_cfg_ext_" + std::to_string(::getpid()) + ".json";
    {
        std::ofstream f(path);
        f << R"JSON5(
{
  "node": { "name": "camera-front", "host_id": "host-1", "metadata": "{\"fmt\":\"yuv\"}" },
  "net": {
    "interfaces": ["192.168.42.1", "10.0.0.5"],
    "tcp_listen": "0.0.0.0:7447",
    "enable_udp": false,
    "enable_ws": true,
    "keepalive_ms": 2000,
    "peer_timeout_ms": 8000,
    "rcvbuf_bytes": 8388608,
    "max_frame_bytes": 16777216
  },
  "registry": { "enabled": false, "segment_name": "yy_reg", "max_nodes": 128, "heartbeat_ms": 500, "dead_ms": 1500 },
  "discovery": {
    "enabled": true,
    "mcast_group": "239.1.2.3",
    "mcast_port": 7500,
    "unicast_peers": ["192.168.42.129:7400"],
    "broadcast": true
  },
  "qos": {
    "default": { "reliability": "best_effort", "history": "keep_all", "depth": 32, "priority": 3, "block_on_full": true },
    "topics": [
      { "pattern": "vehicle/camera/**", "reliability": "best_effort", "transport": "mcast", "mcast_group": "239.255.42.10:7410", "depth": 8 },
      { "pattern": "vehicle/control/#", "reliability": "reliable", "transport": "tcp", "priority": 9, "deadline_ms": 120 }
    ]
  },
  "acl": {
    "allow_nodes": ["camera-*", "display-*"],
    "deny_nodes": ["camera-bad"],
    "allow_cidrs": ["192.168.42.0/24"],
    "deny_topics": ["secret/**"]
  }
}
)JSON5";
    }

    yymw::Config cfg = yymw::Config::create_default();
    cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    std::string err;
    CHECK(yymw::load_config_file(path, cfg, &err));

    // node
    CHECK(cfg.node_name == "camera-front");
    CHECK(cfg.discovery.host_id == "host-1");

    // net
    CHECK(cfg.net.interfaces.size() == 2);
    CHECK(cfg.net.interfaces[0] == "192.168.42.1");
    CHECK(cfg.net.tcp_listen == "0.0.0.0:7447");
    CHECK(cfg.net.enable_udp == false);
    CHECK(cfg.net.enable_ws == true);
    CHECK(cfg.net.keepalive_ms == 2000);
    CHECK(cfg.net.peer_timeout_ms == 8000);
    CHECK(cfg.net.rcvbuf_bytes == 8388608u);
    CHECK(cfg.net.max_frame_bytes == 16777216u);

    // registry
    CHECK(cfg.registry.enabled == false);
    CHECK(cfg.registry.segment_name == "yy_reg");
    CHECK(cfg.registry.max_nodes == 128u);
    CHECK(cfg.registry.heartbeat_ms == 500u);
    CHECK(cfg.registry.dead_ms == 1500u);

    // discovery 扩展
    CHECK(cfg.discovery.mcast_group == "239.1.2.3");
    CHECK(cfg.discovery.mcast_port == 7500);
    CHECK(cfg.discovery.broadcast == true);
    CHECK(cfg.discovery.unicast_peers.size() == 1);
    CHECK(cfg.discovery.unicast_peers[0] == "192.168.42.129:7400");

    std::remove(path.c_str());
}

TEST_CASE( "config ext: qos default + topics + acl parsed" )
{
    const std::string path = "/tmp/yymw_cfg_ext_qos_" + std::to_string(::getpid()) + ".json";
    {
        std::ofstream f(path);
        f << R"JSON5(
{
  "qos": {
    "default": { "reliability": "best_effort", "history": "keep_all", "depth": 32, "priority": 3, "block_on_full": true },
    "topics": [
      { "pattern": "vehicle/camera/**", "reliability": "best_effort", "transport": "mcast", "mcast_group": "239.255.42.10:7410", "depth": 8 },
      { "pattern": "vehicle/control/#", "reliability": "reliable", "transport": "tcp", "priority": 9, "deadline_ms": 120 }
    ]
  },
  "acl": {
    "allow_nodes": ["camera-*", "display-*"],
    "deny_nodes": ["camera-bad"],
    "allow_cidrs": ["192.168.42.0/24"],
    "deny_topics": ["secret/**"]
  }
}
)JSON5";
    }

    yymw::Config cfg = yymw::Config::create_default();
    cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    std::string err;
    CHECK(yymw::load_config_file(path, cfg, &err));

    // qos 默认
    CHECK(cfg.qos_default.reliability == yymw::Reliability::BestEffort);
    CHECK(cfg.qos_default.history == yymw::HistoryKind::KeepAll);
    CHECK(cfg.qos_default.depth == 32u);
    CHECK(cfg.qos_default.priority == 3);
    CHECK(cfg.qos_default.block_on_full == true);

    // qos topics
    CHECK(cfg.qos_topics.size() == 2);
    CHECK(cfg.qos_topics[0].pattern == "vehicle/camera/**");
    CHECK(cfg.qos_topics[0].has_transport);
    CHECK(cfg.qos_topics[0].transport == yymw::TransportKind::Multicast);
    CHECK(cfg.qos_topics[0].transport_endpoint == "239.255.42.10:7410");
    CHECK(cfg.qos_topics[0].depth == 8u);
    CHECK(cfg.qos_topics[1].has_reliability);
    CHECK(cfg.qos_topics[1].reliability == yymw::Reliability::Reliable);
    CHECK(cfg.qos_topics[1].priority == 9);
    CHECK(cfg.qos_topics[1].deadline_ms == 120u);

    // acl
    CHECK(cfg.acl.allow_nodes.size() == 2);
    CHECK(cfg.acl.deny_nodes.size() == 1);
    CHECK(cfg.acl.deny_nodes[0] == "camera-bad");
    CHECK(cfg.acl.allow_cidrs.size() == 1);
    CHECK(cfg.acl.allow_cidrs[0] == "192.168.42.0/24");
    CHECK(cfg.acl.deny_topics.size() == 1);
    CHECK(cfg.acl.deny_topics[0] == "secret/**");
    CHECK(cfg.acl.allow_topics.empty());  // 未出现 → 保持空

    std::remove(path.c_str());
}
