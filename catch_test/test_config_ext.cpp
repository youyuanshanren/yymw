// M2 配置扩展段解析单测（DESIGN §11.2）：net / qos(default+topics) / acl / registry /
// discovery 扩展字段。写入临时 JSON5 后 load_config_file 验证映射正确。
#include <fstream>
#include <string>
#include <unistd.h>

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
    "unicast_peers": ["192.168.42.129:7400"]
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

    yymw::Config cfg = yymw::Config::createDefault();
    cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    std::string err;
    CHECK(yymw::loadConfigFile(path, cfg, &err));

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

    yymw::Config cfg = yymw::Config::createDefault();
    cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    std::string err;
    CHECK(yymw::loadConfigFile(path, cfg, &err));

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

// OPT-02 / DESIGN §18 新增 section：node_role / relay / router / history 解析，
// 含非法枚举值回退（relay.fanout / relay.backpressure）与默认全可选（向后兼容）。
TEST_CASE( "config ext: node_role / relay / router / history sections" )
{
    const std::string path = "/tmp/yymw_cfg_router_" + std::to_string(::getpid()) + ".json";
    {
        std::ofstream f(path);
        f << R"JSON5(
{
  "node_role": { "system_id": "cockpit", "router": true },
  "relay": {
    "enabled": true,
    "fanout": "copy",
    "direct_fallback": false,
    "backpressure": "drop_newest",
    "max_queue_depth": 64
  },
  "router": { "enabled": true, "priority": 120, "advertise": false, "control_services": true },
  "history": {
    "patterns": ["video/**", "imu/#"],
    "max_bytes_per_topic": 1048576,
    "depth": 16,
    "ttl_ms": 5000
  }
}
)JSON5";
    }
    yymw::Config cfg = yymw::Config::createDefault();
    std::string err;
    CHECK(yymw::loadConfigFile(path, cfg, &err));
    CHECK(cfg.node_role.system_id == "cockpit");
    CHECK(cfg.node_role.router == true);
    CHECK(cfg.relay.fanout == "copy");
    CHECK(cfg.relay.direct_fallback == false);
    CHECK(cfg.relay.backpressure == "drop_newest");
    CHECK(cfg.relay.max_queue_depth == 64u);
    CHECK(cfg.router.enabled == true);
    CHECK(cfg.router.priority == 120);
    CHECK(cfg.router.advertise == false);
    CHECK(cfg.history.patterns.size() == 2);
    CHECK(cfg.history.patterns[0] == "video/**");
    CHECK(cfg.history.max_bytes_per_topic == 1048576u);
    CHECK(cfg.history.depth == 16u);
    CHECK(cfg.history.ttl_ms == 5000u);
    std::remove(path.c_str());

    // 非法枚举值 → 回退默认并告警（不报错，保持宽容）
    {
        std::ofstream f(path);
        f << R"JSON5(
{
  "relay": { "fanout": "shm_or_copy", "backpressure": "block_forever" }
}
)JSON5";
    }
    yymw::Config c2 = yymw::Config::createDefault();
    CHECK(yymw::loadConfigFile(path, c2, &err));
    CHECK(c2.relay.fanout == "shm");
    CHECK(c2.relay.backpressure == "drop_oldest");
    std::remove(path.c_str());

    // 缺省 section：全部保持默认（旧配置文件零改动兼容）
    {
        std::ofstream f(path);
        f << "{ \"node\": { \"name\": \"legacy\" } }";
    }
    yymw::Config c3 = yymw::Config::createDefault();
    CHECK(yymw::loadConfigFile(path, c3, &err));
    CHECK(c3.node_role.router == false);
    CHECK(c3.router.enabled == false);
    CHECK(c3.relay.enabled == true);
    CHECK(c3.history.patterns.empty());
    std::remove(path.c_str());
}

// DESIGN §9.5 / §18.7 新增：discovery.scope（发现作用域）与 router.peers
// （router 静态互联）解析，含非法 scope 回退与缺省兼容。
TEST_CASE( "config ext: discovery.scope / router.peers" )
{
    const std::string path =
        "/tmp/yymw_cfg_scope_" + std::to_string(::getpid()) + ".json";
    {
        std::ofstream f(path);
        f << R"JSON5(
{
  "discovery": { "enabled": true, "scope": "local" },
  "router": {
    "enabled": true,
    "peers": [ "192.168.42.10:7447", "tcp/192.168.42.11:7447" ]
  }
}
)JSON5";
    }
    yymw::Config cfg = yymw::Config::createDefault();
    std::string err;
    CHECK(yymw::loadConfigFile(path, cfg, &err));
    CHECK(cfg.discovery.scope == "local");
    CHECK(cfg.router.peers.size() == 2);
    CHECK(cfg.router.peers[0] == "192.168.42.10:7447");
    CHECK(cfg.router.peers[1] == "tcp/192.168.42.11:7447");
    std::remove(path.c_str());

    // 非法 scope → 回退 "all" 并告警（不报错，保持宽容）
    {
        std::ofstream f(path);
        f << R"JSON5(
{ "discovery": { "scope": "world" } }
)JSON5";
    }
    yymw::Config c2 = yymw::Config::createDefault();
    CHECK(yymw::loadConfigFile(path, c2, &err));
    CHECK(c2.discovery.scope == "all");
    std::remove(path.c_str());

    // 缺省 section：scope="all"、peers 空（旧配置文件零改动兼容）
    {
        std::ofstream f(path);
        f << "{ \"node\": { \"name\": \"legacy\" } }";
    }
    yymw::Config c3 = yymw::Config::createDefault();
    CHECK(yymw::loadConfigFile(path, c3, &err));
    CHECK(c3.discovery.scope == "all");
    CHECK(c3.router.peers.empty());
    std::remove(path.c_str());
}
