// ACL 运行时 e2e（DESIGN §12 生效点）：AclEngine 已接入 CoreBackend 的
//   发布层（本机 publish 拒绝 + SHM 路径）、订阅层（本地创建 nullptr +
//   远端 SUB 拒绝登记）、连接层（deny 节点名/来源 IP 拒绝即关闭）、
//   RPC（service 按 topic 规则校验）。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_result.h"
#include "yymw/rpc_server.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

static constexpr std::uint16_t kPortA = 17610;  // A（ACL 策略节点）监听
static constexpr std::uint16_t kPortC = 17611;  // C（被 deny 的节点）监听

int main()
{
    // =================================================================
    // Part 1：发布层 + 订阅层（本地创建、远端 SUB 拒绝登记）
    // =================================================================
    yymw::Config ca = yymw::Config::create_default();
    ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca.node_name = "acl-A";
    ca.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPortA);
    ca.shm.mode = yymw::ShmMode::Disabled;
    ca.acl.deny_topics = {"secret/**"};
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();  // 用于查询远端订阅登记（has_remote_subscriber）
    auto A = std::make_unique<yymw::Middleware>(std::move(beA));
    CHECK(A->initialize(ca));

    yymw::Config cb = yymw::Config::create_default();
    cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb.node_name = "acl-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPortA);
    cb.shm.mode = yymw::ShmMode::Disabled;
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    // 订阅层：本地命中 deny → create_subscriber 返回 nullptr
    CHECK(A->create_subscriber("secret/**", [](const yymw::Message&) {}) == nullptr);

    std::atomic<int> open_recv{0}, secret_recv{0};
    auto subB_open = B->create_subscriber("open/#", [&](const yymw::Message&) {
        open_recv.fetch_add(1);
    });
    auto subB_secret = B->create_subscriber("secret/#", [&](const yymw::Message&) {
        secret_recv.fetch_add(1);
    });
    CHECK(subB_open != nullptr && subB_secret != nullptr);
    auto pubA = A->create_publisher("open/evt");
    auto pubA_secret = A->create_publisher("secret/evt");
    CHECK(pubA != nullptr && pubA_secret != nullptr);

    // 等建连 + SUB 传播
    bool conn = false;
    for (int i = 0; i < 200 && !conn; ++i) {
        conn = A->stats().peers_connected >= 1;
        std::this_thread::sleep_for(10ms);
    }
    CHECK(conn);
    std::this_thread::sleep_for(200ms);

    // 订阅层：远端 SUB 命中 deny → 发布端不登记该订阅
    CHECK(!ra->has_remote_subscriber("secret/x"));  // secret/# 的 SUB 被拒
    CHECK(ra->has_remote_subscriber("open/x"));     // open/# 的 SUB 正常登记

    // 发布层：deny topic 发布返回 false，open 正常；远端仅收到 open
    CHECK(!pubA_secret->publish("s1"));
    CHECK(pubA->publish("o1"));
    CHECK(pubA->publish("o2"));
    for (int i = 0; i < 100 && open_recv.load() < 2; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(open_recv.load() == 2);
    CHECK(secret_recv.load() == 0);
    std::printf("part1: publish/subscribe ACL ok (open=2, secret=0)\n");

    // =================================================================
    // Part 2：连接层（deny 节点名 → 拒绝即关闭）
    // =================================================================
    yymw::Config cc = yymw::Config::create_default();
    cc.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cc.node_name = "evil-1";  // 命中 A 的 deny_nodes
    cc.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPortC);
    cc.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPortA);
    cc.shm.mode = yymw::ShmMode::Disabled;
    cc.net.peer_timeout_ms = 500;
    cc.net.keepalive_ms = 100;
    auto C = std::make_unique<yymw::Middleware>();
    CHECK(C->initialize(cc));
    std::atomic<int> c_recv{0};
    auto subC = C->create_subscriber("open/#", [&](const yymw::Message&) {
        c_recv.fetch_add(1);
    });
    CHECK(subC != nullptr);

    // A 未配置 deny_nodes 前的 peers_connected 是 1（B）；为 C 单独建策略节点 D
    // （同一 ACL 语义，独立监听）验证连接层拒绝。
    A->shutdown();
    B->shutdown();

    yymw::Config cd = yymw::Config::create_default();
    cd.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cd.node_name = "acl-D";
    cd.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPortA);
    cd.shm.mode = yymw::ShmMode::Disabled;
    cd.acl.deny_nodes = {"evil-*"};  // 节点名维度
    auto D = std::make_unique<yymw::Middleware>();
    CHECK(D->initialize(cd));

    // C 的重连窗口内不断尝试连 D；D 的连接层应拒绝并关闭
    std::this_thread::sleep_for(1500ms);
    CHECK(D->stats().peers_connected == 0);  // evil-1 未被登记
    std::printf("part2: connection ACL ok (denied node not registered)\n");

    // =================================================================
    // Part 3：RPC（service 按 topic 规则校验）
    // =================================================================
    // D 的 topic 维度为空（仅 deny_nodes）→ service 注册不受限（语义正确性验证）。
    auto srvD = D->create_rpc_server("rpc/denied", [](const std::string& r) { return r; });
    CHECK(srvD != nullptr);
    srvD->shutdown();
    D->shutdown();

    yymw::Config ce = yymw::Config::create_default();
    ce.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ce.node_name = "acl-E";
    ce.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPortA);
    ce.shm.mode = yymw::ShmMode::Disabled;
    ce.acl.allow_topics = {"api/**"};  // topic 白名单：名单外全部拒绝
    auto E = std::make_unique<yymw::Middleware>();
    CHECK(E->initialize(ce));
    CHECK(E->create_rpc_server("rpc/out-of-allow", [](const std::string& r) { return r; }) ==
          nullptr);  // allow 非空且未命中 → 拒绝
    auto srvE = E->create_rpc_server("api/echo", [](const std::string& r) { return "E:" + r; });
    CHECK(srvE != nullptr);

    yymw::Config cf = yymw::Config::create_default();
    cf.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cf.node_name = "acl-F";
    cf.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPortA);
    cf.shm.mode = yymw::ShmMode::Disabled;
    auto F = std::make_unique<yymw::Middleware>();
    CHECK(F->initialize(cf));
    auto cli = F->create_rpc_client("api/echo");
    auto cli_bad = F->create_rpc_client("rpc/out-of-allow");
    CHECK(cli != nullptr && cli_bad != nullptr);
    std::this_thread::sleep_for(500ms);

    yymw::RpcResult r;
    CHECK(cli->call("ping", r, 2000));
    CHECK(r.ok() && r.value == "E:ping");
    // 服务端从未注册该 service（本地创建被拒）→ 客户端 NoService/Timeout
    CHECK(!cli_bad->call("ping", r, 500));
    CHECK(r.status == yymw::RpcStatus::NoService || r.status == yymw::RpcStatus::Timeout);
    std::printf("part3: rpc ACL ok (allowed=%s, denied status=%d)\n", r.value.c_str(),
                static_cast<int>(r.status));

    cli->shutdown();
    cli_bad->shutdown();
    srvE->shutdown();
    subB_open->shutdown();
    subB_secret->shutdown();
    subC->shutdown();
    pubA->shutdown();
    pubA_secret->shutdown();
    F->shutdown();
    E->shutdown();
    C->shutdown();
    std::printf("test_acl_runtime: OK\n");
    return 0;
}
