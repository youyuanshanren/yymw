// =============================================================================
// config_demo — Config 结构体配置 / Endpoint（DESIGN §3.3 / §11）：
// 结构体字段设置与初始化、端点全 scheme 解析与回写。
// =============================================================================
#include <cstdio>
#include <memory>
#include <string>

#include "yymw/config.h"
#include "yymw/endpoint.h"
#include "yymw/middleware.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
    // ---- Config 结构体配置：直接设置字段 ----
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.node_name        = "preset-name";
    cfg.uuid             = "demo-node-1";
    cfg.qos_default.reliability = yymw::Reliability::BestEffort;
    cfg.listen_endpoint  = "tcp/0.0.0.0:17604";
    cfg.advanced.net.connect_retry_ms = 1234;
    cfg.advanced.chunked.enabled    = true;
    cfg.advanced.chunked.threshold  = 1024;
    cfg.advanced.chunked.chunk_size = 800;
    cfg.advanced.discovery.beacon_ms = 200;
    cfg.advanced.discovery.lease_ms  = 900;

    CHECK(cfg.uuid == "demo-node-1");
    CHECK(cfg.node_name == "preset-name");
    CHECK(cfg.qos_default.reliability == yymw::Reliability::BestEffort);
    CHECK(cfg.listen_endpoint == "tcp/0.0.0.0:17604");
    CHECK(cfg.advanced.net.connect_retry_ms == 1234);
    CHECK(cfg.chunked.enabled && cfg.chunked.threshold == 1024 && cfg.chunked.chunk_size == 800);
    CHECK(cfg.discovery.beacon_ms == 200);

    // ---- 用结构体配置真实初始化（驱动建监听）----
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

    std::printf("config_demo: PASS\n");
    return 0;
}
