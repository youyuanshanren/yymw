// router 配置解析单测：注释、旧 schema 兼容、P1 隔离、has_* 三态、
// 数组清空防渗漏、枚举别名/非法值、schema_version、bridge 配置回归。
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "catch.hpp"

#include "router_config.h"
#include "yymw/config.h"

namespace {

std::string tempPath( const char* tag )
{
    return std::string( "/tmp/yymw_router_cfg_" ) + tag + "_"
           + std::to_string( ::getpid() ) + ".json";
}

void writeFile( const std::string& path, const std::string& text )
{
    std::ofstream f( path );
    f << text;
}

std::string sourcePath( const char* relative )
{
    std::string file = __FILE__;
    const auto slash = file.find_last_of( '/' );
    const std::string dir =
        slash == std::string::npos ? std::string( "." ) : file.substr( 0, slash );
    return dir + "/" + relative;
}

std::string bridgePath( const char* name )
{
    const std::vector<std::string> candidates = {
        sourcePath( ( std::string( "../bridge/" ) + name ).c_str() ),
        std::string( "bridge/" ) + name,
        std::string( "../bridge/" ) + name,
    };
    for ( const auto& c : candidates )
    {
        std::ifstream in( c );
        if ( in )
        {
            return c;
        }
    }
    return candidates[0];
}

}  // namespace

TEST_CASE( "router config: comments + merge + precedence" )
{
    const std::string path = tempPath( "merge" );
    writeFile( path, R"JSON5(
{
  // 行注释
  "schema_version": 1,
  /* 块注释 */
  "uuid": "flat-uuid",
  "connect_endpoint": "tcp/127.0.0.1:1",
  "node": { "uuid": "node-abc", "name": "cam", "host_id": "node-host" },
  "transport": { "connect_endpoint": "tcp/127.0.0.1:7447", "connect_retry_ms": 5000 },
  "discovery": { "host_id": "disc-host", "lease_ms": 4000 },
  "chunked": { "enabled": false }
}
)JSON5" );
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.chunked.threshold = 777;  // 预置值应保留
    std::string err;
    CHECK( loadRouterConfigFile( path, cfg, &err ) );
    CHECK( err.empty() );
    CHECK( cfg.uuid == "node-abc" );                       // node 覆盖扁平
    CHECK( cfg.node_name == "cam" );
    CHECK( cfg.discovery.host_id == "disc-host" );         // discovery 覆盖 node
    CHECK( cfg.connect_endpoint == "tcp/127.0.0.1:7447" ); // transport 覆盖扁平
    CHECK( cfg.net.connect_retry_ms == 5000u );
    CHECK( cfg.discovery.lease_ms == 4000u );
    CHECK( cfg.chunked.enabled == false );
    CHECK( cfg.chunked.threshold == 777 );                 // 未出现字段保留
    std::remove( path.c_str() );
}

TEST_CASE( "router config: schema_version fatal errors" )
{
    const std::string path = tempPath( "schema" );
    std::string err;

    writeFile( path, R"({ "schema_version": 2 })" );
    yymw::Config c1 = yymw::Config::createDefault();
    CHECK( !loadRouterConfigFile( path, c1, &err ) );
    CHECK( !err.empty() );

    writeFile( path, R"({ "schema_version": "1" })" );
    yymw::Config c2 = yymw::Config::createDefault();
    CHECK( !loadRouterConfigFile( path, c2, &err ) );

    writeFile( path, R"({ "schema_version": 1, "node": { "name": "ok" } })" );
    yymw::Config c3 = yymw::Config::createDefault();
    CHECK( loadRouterConfigFile( path, c3, &err ) );
    CHECK( c3.node_name == "ok" );

    // 语法错误 / 文件不存在
    writeFile( path, "{ bad json" );
    yymw::Config c4 = yymw::Config::createDefault();
    CHECK( !loadRouterConfigFile( path, c4, &err ) );
    yymw::Config c5 = yymw::Config::createDefault();
    CHECK( !loadRouterConfigFile( "/tmp/missing_yymw_router_cfg.json", c5, &err ) );
    std::remove( path.c_str() );
}

TEST_CASE( "router config: P1 isolation keeps section atomic" )
{
    const std::string path = tempPath( "p1" );
    writeFile( path, R"JSON5(
{
  "listen_endpoint": "tcp/0.0.0.0:9999",
  "net": { "keepalive_ms": "bad-type" },
  "discovery": { "beacon_ms": 111 },
  "registry": { "max_nodes": 99 },
  "uuid": "still-applied"
}
)JSON5" );
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.listen_endpoint = "tcp/127.0.0.1:1";
    cfg.net.keepalive_ms = 123;
    cfg.discovery.beacon_ms = 999;
    std::string err;
    CHECK( loadRouterConfigFile( path, cfg, &err ) );
    CHECK( cfg.listen_endpoint == "tcp/0.0.0.0:9999" );
    CHECK( cfg.net.keepalive_ms == 123u );          // 段内错误整段回滚
    CHECK( cfg.discovery.beacon_ms == 111u );       // 其它段照常生效
    CHECK( cfg.registry.max_nodes == 99u );
    CHECK( cfg.uuid == "still-applied" );
    std::remove( path.c_str() );

    // 整段非 object：该段保持原值，其它段生效
    writeFile( path, R"JSON5(
{
  "discovery": "not-an-object",
  "listen_endpoint": "tcp/0.0.0.0:8888"
}
)JSON5" );
    yymw::Config c2 = yymw::Config::createDefault();
    c2.discovery.beacon_ms = 777;
    CHECK( loadRouterConfigFile( path, c2, &err ) );
    CHECK( c2.discovery.beacon_ms == 777u );
    CHECK( c2.listen_endpoint == "tcp/0.0.0.0:8888" );
    std::remove( path.c_str() );
}

TEST_CASE( "router config: qos has_* tri-state and array no-leak" )
{
    const std::string path = tempPath( "qos" );
    writeFile( path, R"JSON5(
{
  "qos": {
    "default": { "reliability": "besteffort", "history": "keepall", "depth": 32 },
    "topics": [
      { "pattern": "a/**", "reliability": "best_effort", "transport": "mcast", "mcast_group": "239.1.1.1:7400" },
      { "pattern": "b/#", "reliability": "not-valid", "depth": 8 }
    ]
  }
}
)JSON5" );
    yymw::Config cfg = yymw::Config::createDefault();
    yymw::QosTopicRule preset;
    preset.pattern = "old";
    preset.depth   = 99;
    cfg.qos_topics.push_back( preset );
    std::string err;
    CHECK( loadRouterConfigFile( path, cfg, &err ) );

    CHECK( cfg.qos_default.reliability == yymw::Reliability::BestEffort );
    CHECK( cfg.qos_default.history == yymw::HistoryKind::KeepAll );
    CHECK( cfg.qos_default.depth == 32u );

    REQUIRE( cfg.qos_topics.size() == 2 );
    CHECK( cfg.qos_topics[0].pattern == "a/**" );
    CHECK( cfg.qos_topics[0].has_reliability );
    CHECK( cfg.qos_topics[0].has_transport );
    CHECK( cfg.qos_topics[0].transport == yymw::TransportKind::Multicast );
    CHECK( cfg.qos_topics[0].transport_endpoint == "239.1.1.1:7400" );
    CHECK( cfg.qos_topics[0].depth == 0u );  // 预置 depth=99 不渗漏

    CHECK( cfg.qos_topics[1].pattern == "b/#" );
    CHECK( !cfg.qos_topics[1].has_reliability );  // 非法枚举不置位
    CHECK( !cfg.qos_topics[1].has_transport );
    CHECK( cfg.qos_topics[1].depth == 8u );

    // JSON 不含 topics 时保留预置数组
    writeFile( path, R"JSON5({ "qos": { "default": { "depth": 16 } } })JSON5" );
    yymw::Config c2 = yymw::Config::createDefault();
    c2.qos_topics.push_back( preset );
    CHECK( loadRouterConfigFile( path, c2, &err ) );
    REQUIRE( c2.qos_topics.size() == 1 );
    CHECK( c2.qos_topics[0].depth == 99u );
    std::remove( path.c_str() );
}

TEST_CASE( "router config: enum aliases and controlled strings" )
{
    const std::string path = tempPath( "enum" );
    writeFile( path, R"JSON5(
{
  "node": { "reliability": "besteffort" },
  "shm": { "mode": "external", "alloc_mode": "pooled" },
  "discovery": { "scope": "world" },
  "relay": { "fanout": "bad", "backpressure": "bad" },
  "inproc": { "overflow": "bad" },
  "router": { "peers": ["1.2.3.4:7447"] }
}
)JSON5" );
    yymw::Config cfg = yymw::Config::createDefault();
    std::string err;
    CHECK( loadRouterConfigFile( path, cfg, &err ) );
    CHECK( cfg.qos_default.reliability == yymw::Reliability::BestEffort );
    CHECK( cfg.shm.mode == yymw::ShmMode::External );
    CHECK( cfg.shm.alloc_mode == yymw::ShmAllocMode::Pooled );
    CHECK( cfg.discovery.scope == "all" );
    CHECK( cfg.relay.fanout == "shm" );
    CHECK( cfg.relay.backpressure == "drop_oldest" );
    CHECK( cfg.inproc.overflow == "drop_oldest" );
    REQUIRE( cfg.router.peers.size() == 1 );
    std::remove( path.c_str() );

    // 非法枚举保留预置值
    writeFile( path, R"JSON5(
{
  "node": { "reliability": "bogus" },
  "shm": { "mode": "bogus" }
}
)JSON5" );
    yymw::Config c2 = yymw::Config::createDefault();
    c2.qos_default.reliability = yymw::Reliability::BestEffort;
    c2.shm.mode    = yymw::ShmMode::Disabled;
    CHECK( loadRouterConfigFile( path, c2, &err ) );
    CHECK( c2.qos_default.reliability == yymw::Reliability::BestEffort );
    CHECK( c2.shm.mode == yymw::ShmMode::Disabled );
    std::remove( path.c_str() );
}

TEST_CASE( "router config: new log/ipc_dir/qnx fields and custom ptr preserved" )
{
    const std::string path = tempPath( "newfields" );
    writeFile( path, R"JSON5(
{
  "log": { "level": "debug" },
  "net": { "ipc_dir": "/tmp/yymw_ipc", "ipc_path": "/tmp/yymw_ipc/x.sock" },
  "shm": {
    "qnx_typed_memory": { "enabled": true, "device_path": "/dev/mem/ram/typed" }
  }
}
)JSON5" );
    yymw::Config cfg = yymw::Config::createDefault();
    std::string err;
    CHECK( loadRouterConfigFile( path, cfg, &err ) );
    CHECK( cfg.log.has_level );
    CHECK( cfg.log.level == yymw::LogLevel::Debug );
    CHECK( cfg.net.ipc_dir == "/tmp/yymw_ipc" );
    CHECK( cfg.net.ipc_path == "/tmp/yymw_ipc/x.sock" );
    CHECK( cfg.shm.qnx_typed_memory.enabled );
    CHECK( cfg.shm.qnx_typed_memory.device_path == "/dev/mem/ram/typed" );
    CHECK( cfg.shm.custom_provider == nullptr );
    CHECK( cfg.shm.custom_attacher == nullptr );
    std::remove( path.c_str() );
}

TEST_CASE( "router config: bridge json files load" )
{
    std::string err;

    yymw::Config linuxCfg = yymw::Config::createDefault();
    CHECK( loadRouterConfigFile(
        bridgePath( "router_linux.json" ), linuxCfg, &err ) );
    CHECK( linuxCfg.node_name == "bridge-router" );
    CHECK( linuxCfg.listen_endpoint == "tcp/0.0.0.0:7447" );
    CHECK( linuxCfg.node_role.router );
    CHECK( linuxCfg.router.enabled );
    CHECK( !linuxCfg.router.control_services );
    CHECK( linuxCfg.relay.fanout == "copy" );
    CHECK( linuxCfg.shm.mode == yymw::ShmMode::Disabled );
    CHECK( !linuxCfg.registry.enabled );
    CHECK( linuxCfg.discovery.scope == "local" );

    yymw::Config androidCfg = yymw::Config::createDefault();
    CHECK( loadRouterConfigFile(
        bridgePath( "node_android.json" ), androidCfg, &err ) );
    CHECK( androidCfg.node_name == "android-bridge" );
    CHECK( androidCfg.node_role.system_id == "android" );
    CHECK( androidCfg.connect_endpoint == "tcp/192.168.42.1:7447" );
    CHECK( androidCfg.shm.mode == yymw::ShmMode::Disabled );

    yymw::Config winCfg = yymw::Config::createDefault();
    CHECK( loadRouterConfigFile(
        bridgePath( "node_win.json" ), winCfg, &err ) );
    CHECK( winCfg.node_name == "win-bridge" );
    CHECK( winCfg.connect_endpoint == "tcp/10.75.50.193:7447" );
}
