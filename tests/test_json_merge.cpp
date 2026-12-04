// MiniJson 配置合并单测（DESIGN §11）：JSON5 注释、分组优先、部分字段覆盖、
// 未出现字段保留原值。使用内置 load_config_file（零第三方依赖）。
#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>

#include "yymw/config.h"
#include "yymw/config_loader.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
    const std::string path = "/tmp/yymw_json_merge_" + std::to_string(::getpid()) + ".json";
    {
        std::ofstream f(path);
        f << R"JSON5(
{
  // 行注释应被忽略
  "schema_version": 1,
  /* 块注释 */
  "node": {
    "uuid": "node-abc",
    "reliability": "best_effort"
  },
  "transport": {
    "connect_endpoint": "tcp/127.0.0.1:7447",
    "listen_endpoint": "tcp/0.0.0.0:7448",
    "connect_retry_ms": 5000
  },
  "shm": {
    "threshold": 8192
  },
  "chunked": {
    "enabled": false,
    "chunk_size": 1024
  },
  "discovery": {
    "lease_ms": 4000,
    "peers": ["tcp/127.0.0.1:7460", "tcp/127.0.0.1:7461"]
  }
}
)JSON5";
    }

    yymw::Config cfg = yymw::Config::create_default();
    cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    std::string err;
    CHECK(yymw::load_config_file(path, cfg, &err));

    CHECK(cfg.uuid == "node-abc");
    CHECK(cfg.reliability == yymw::Reliability::BestEffort);
    CHECK(cfg.connect_endpoint == "tcp/127.0.0.1:7447");
    CHECK(cfg.listen_endpoint == "tcp/0.0.0.0:7448");
    CHECK(cfg.connect_retry_ms == 5000);
    CHECK(cfg.shm.threshold == 8192);
    CHECK(cfg.chunked.enabled == false);
    CHECK(cfg.chunked.chunk_size == 1024);
    CHECK(cfg.discovery.lease_ms == 4000);
    CHECK(cfg.discovery.peers.size() == 2);

    // 未出现在文件中的字段应保留默认值（合并语义，非全量替换）
    yymw::Config def = yymw::Config::create_default();
    def.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    CHECK(cfg.shm.segment_size == def.shm.segment_size);
    CHECK(cfg.chunked.threshold == def.chunked.threshold);

    // 文件不存在应失败
    yymw::Config c2 = yymw::Config::create_default();
    c2.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    CHECK(!yymw::load_config_file("/tmp/definitely_missing_yymw_cfg.json", c2, &err));

    // 空对象不应破坏基线（保留传入值）
    {
        std::ofstream g(path);
        g << "{}";
    }
    yymw::Config c3 = yymw::Config::create_default();
    c3.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    c3.uuid = "keep-me";
    CHECK(yymw::load_config_file(path, c3, &err));
    CHECK(c3.uuid == "keep-me");

    std::remove(path.c_str());
    std::printf("test_json_merge: OK\n");
    return 0;
}
