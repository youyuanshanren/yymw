// =============================================================================
// config_demo — Config / ConfigLoader（load_config_file）/ Endpoint（DESIGN §3.3
// / §11）：JSON 文件加载与默认值合并、端点全 scheme 解析与回写。
// =============================================================================
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

#include "yymw/config.h"
#include "yymw/config_loader.h"
#include "yymw/endpoint.h"
#include "yymw/middleware.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

static const char* kJson = R"({
  // yymw demo 配置（支持 // 注释）
  "node": { "uuid": "demo-node-1", "reliability": "best_effort" },
  "transport": {
    "listen_endpoint": "tcp/0.0.0.0:17604",
    "connect_retry_ms": 1234
  },
  "chunked": { "enabled": true, "threshold": 1024, "chunk_size": 800 },
  "discovery": { "enabled": false, "beacon_ms": 200, "lease_ms": 900 }
})";

int main()
{
    // ---- Config::create_default + load_config_file 合并 ----
    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "preset-name";  // 文件未覆盖的字段保留默认

    const char* path = "yymw_config_demo.json";
    {
        std::ofstream f(path);
        f << kJson;
    }
    std::string err;
    CHECK(load_config_file(path, cfg, &err));
    CHECK(cfg.uuid == "demo-node-1");
    CHECK(cfg.node_name == "preset-name");                    // 未覆盖字段保留
    CHECK(cfg.reliability == yymw::Reliability::BestEffort);  // 字符串→枚举
    CHECK(cfg.listen_endpoint == "tcp/0.0.0.0:17604");
    CHECK(cfg.connect_retry_ms == 1234);
    CHECK(cfg.chunked.enabled && cfg.chunked.threshold == 1024 && cfg.chunked.chunk_size == 800);
    CHECK(!cfg.discovery.enabled && cfg.discovery.beacon_ms == 200);

    // ---- 用加载的配置真实初始化（JSON 驱动建监听）----
    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));
    auto st = mw->stats();
    CHECK(!st.node_id.empty());
    mw->shutdown();

    // ---- Endpoint：全 scheme 解析 ----
    {
        auto e = yymw::Endpoint::parse("tcp/192.168.42.1:7447");
        CHECK(e.ok() && e.kind == yymw::TransportKind::Tcp);
        CHECK(e.host == "192.168.42.1" && e.port == 7447);
        CHECK(yymw::Endpoint::parse(e.to_string()).ok());
    }
    {
        auto e = yymw::Endpoint::parse("udp/10.0.0.5:7448");
        CHECK(e.ok() && e.kind == yymw::TransportKind::Udp);
    }
    {
        auto e = yymw::Endpoint::parse("mcast/239.255.0.1:7400@if=eth0");
        CHECK(e.ok() && e.kind == yymw::TransportKind::Multicast);
        CHECK(e.host == "239.255.0.1" && e.port == 7400 && e.iface == "eth0");
    }
    {
        auto e = yymw::Endpoint::parse("bcast/192.168.42.255:7400");
        CHECK(e.ok() && e.kind == yymw::TransportKind::Broadcast);
    }
    {
        auto e = yymw::Endpoint::parse("ipc//tmp/yymw.sock");
        CHECK(e.ok() && e.kind == yymw::TransportKind::Ipc);
        CHECK(e.path == "/tmp/yymw.sock");
    }
    {
        auto e = yymw::Endpoint::parse("shm/domain0");
        CHECK(e.ok() && e.kind == yymw::TransportKind::Shm);
        CHECK(e.host == "domain0");
    }
    {
        auto e = yymw::Endpoint::parse("not-a-scheme");
        CHECK(!e.ok() && e.kind == yymw::TransportKind::Unknown);
    }

    std::remove(path);
    std::printf("config_demo: PASS\n");
    return 0;
}
