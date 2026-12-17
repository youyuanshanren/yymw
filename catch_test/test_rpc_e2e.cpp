// M5 e2e：自研 core 后端的 RPC 闭环验证（DESIGN §8/§13.7）。
//   Part 1  本节点服务：注册 + 同步/异步/RpcResult 重载，本机直调无网络
//   Part 2  跨节点 TCP：服务通告 → 同步调用 + callAsync + RpcResult
//   Part 3  无服务：未提供的服务 → RpcStatus::NoService
//   Part 4  超时：handler 耗时 > 超时 → RpcStatus::Timeout
//   Part 5  并发：多线程同时发起调用，全部正确返回
//   Part 6  大载荷：≥1MB 请求/响应经 TCP 可靠通道原样往返
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "backend/core/core_backend.h"
#include "yymw/middleware.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_result.h"
#include "yymw/rpc_server.h"

using namespace std::chrono_literals;

namespace {
bool wait_until(const std::function<bool()>& pred, int timeout_ms)
{
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(timeout_ms)) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}
}  // namespace

TEST_CASE( "rpc e2e: local service sync/async/RpcResult" )
{
    // =================================================================
    // Part 1：本节点服务（本机直调，不经网络）
    // =================================================================
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.node_name = "rpc-self";
    auto be = std::make_unique<yymw::CoreBackend>(cfg);
    yymw::Middleware mw(std::move(be));
    CHECK(mw.initialize(cfg));

    auto server = mw.createRpcServer(
        "echo", [](const std::string& req) { return "echo:" + req; });
    CHECK(server != nullptr);

    auto client = mw.createRpcClient("echo");
    CHECK(client != nullptr);

    // 同步（旧签名）
    CHECK(client->call("hi") == "echo:hi");

    // RpcResult 重载
    yymw::RpcResult r;
    CHECK(client->call("world", r, 2000));
    CHECK(r.ok());
    CHECK(r.status == yymw::RpcStatus::Ok);
    CHECK(r.value == "echo:world");

    // 异步
    std::promise<std::string> pr;
    auto fut = pr.get_future();
    client->callAsync(
        "async", [&pr](const yymw::RpcResult& res) { pr.set_value(res.value); }, 2000);
    CHECK(fut.wait_for(2s) == std::future_status::ready);
    CHECK(fut.get() == "echo:async");

    client->shutdown();
    server->shutdown();
    mw.shutdown();
}

TEST_CASE( "rpc e2e: cross-node TCP sync/async/RpcResult" )
{
    // =================================================================
    // Part 2：跨节点（A 提供服务，B 零配置自动发现并调用）
    // =================================================================
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-rpc-e2e";
    ca.registry.heartbeat_ms = 200;
    ca.registry.dead_ms = 600;
    ca.node_name = "rpc-A";
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));

    auto server = A.createRpcServer(
        "sum", [](const std::string& req) {
            // 约定：req = "a,b" → 返回 a+b
            auto c = req.find(',');
            long a = std::stol(req.substr(0, c));
            long b = std::stol(req.substr(c + 1));
            return std::to_string(a + b);
        });
    CHECK(server != nullptr);

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-rpc-e2e";
    cb.registry.heartbeat_ms = 200;
    cb.registry.dead_ms = 600;
    cb.node_name = "rpc-B";
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    // 先创建 RPC client（注册 "sum" 为 sub pattern，让 auto-discovery 能匹配）
    auto client = B.createRpcClient("sum");
    CHECK(client != nullptr);

    // 零配置自动发现建连 + 服务通告传播
    CHECK(wait_until([&] { return B.stats().peers_connected > 0; }, 5000));
    // 等待服务通告（MSG_SVC_ADVERTISE）传播到 B
    CHECK(wait_until([&] { return rb->hasRemoteService("sum"); }, 5000));

    CHECK(client->call("2,3", 3000) == "5");

    yymw::RpcResult r;
    CHECK(client->call("10,20", r, 3000));
    CHECK(r.ok());
    CHECK(r.value == "30");

    std::promise<std::string> pr;
    auto fut = pr.get_future();
    client->callAsync(
        "7,8",
        [&pr](const yymw::RpcResult& res) {
            pr.set_value(res.ok() ? res.value : std::string("!err"));
        },
        3000);
    CHECK(fut.wait_for(3s) == std::future_status::ready);
    CHECK(fut.get() == "15");

    client->shutdown();
    server->shutdown();
    B.shutdown();
    A.shutdown();
}

TEST_CASE( "rpc e2e: no service returns NoService" )
{
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.node_name = "rpc-nosvc";
    auto be = std::make_unique<yymw::CoreBackend>(cfg);
    yymw::Middleware mw(std::move(be));
    CHECK(mw.initialize(cfg));
    auto client = mw.createRpcClient("does/not/exist");
    CHECK(client != nullptr);
    yymw::RpcResult r;
    CHECK(!client->call("x", r, 1000));
    CHECK(r.status == yymw::RpcStatus::NoService);
    client->shutdown();
    mw.shutdown();
}

TEST_CASE( "rpc e2e: slow handler returns Timeout" )
{
    // =================================================================
    // Part 4：超时 → Timeout（跨节点，handler 慢于客户端超时）
    // =================================================================
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-rpc-slow";
    ca.node_name = "rpc-slow-A";
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));

    auto server = A.createRpcServer("slow", [](const std::string& req) {
        std::this_thread::sleep_for(600ms);
        return "done:" + req;
    });
    CHECK(server != nullptr);

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-rpc-slow";
    cb.node_name = "rpc-slow-B";
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    auto client = B.createRpcClient("slow");
    CHECK(client != nullptr);

    CHECK(wait_until([&] { return B.stats().peers_connected > 0; }, 5000));
    CHECK(wait_until([&] { return rb->hasRemoteService("slow"); }, 5000));

    yymw::RpcResult r;
    auto t0 = std::chrono::steady_clock::now();
    CHECK(!client->call("go", r, 150));  // 150ms 超时 < 600ms handler
    auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    CHECK(r.status == yymw::RpcStatus::Timeout);
    CHECK(dt < 500);  // 应快速返回，不被 handler 阻塞

    client->shutdown();
    server->shutdown();
    B.shutdown();
    A.shutdown();
}

TEST_CASE( "rpc e2e: concurrent calls all correct" )
{
    // =================================================================
    // Part 5：并发调用（本节点服务，多线程同时发起）
    // =================================================================
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.node_name = "rpc-conc";
    auto be = std::make_unique<yymw::CoreBackend>(cfg);
    yymw::Middleware mw(std::move(be));
    CHECK(mw.initialize(cfg));
    auto server = mw.createRpcServer(
        "id", [](const std::string& req) { return req; });
    auto client = mw.createRpcClient("id");
    CHECK(server != nullptr);
    CHECK(client != nullptr);

    const int T = 8, PER = 50;
    std::atomic<int> ok_count{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < T; ++t) {
        ths.emplace_back([&, t] {
            for (int i = 0; i < PER; ++i) {
                std::string req = "t" + std::to_string(t) + "-" + std::to_string(i);
                yymw::RpcResult r;
                if (client->call(req, r, 3000) && r.value == req) {
                    ok_count.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : ths) {
        th.join();
    }
    CHECK(ok_count.load() == T * PER);

    client->shutdown();
    server->shutdown();
    mw.shutdown();
}

TEST_CASE( "rpc e2e: large payload round-trip over TCP" )
{
    // =================================================================
    // Part 6：大载荷（≥1MB 请求/响应经 TCP 原样往返）
    // =================================================================
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-rpc-big";
    ca.node_name = "rpc-big-A";
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));

    // 服务端回显并附加前缀（响应同样为大载荷）
    auto server = A.createRpcServer("big", [](const std::string& req) {
        return std::string("big:") + req;
    });
    CHECK(server != nullptr);

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-rpc-big";
    cb.node_name = "rpc-big-B";
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    auto client = B.createRpcClient("big");
    CHECK(client != nullptr);

    CHECK(wait_until([&] { return B.stats().peers_connected > 0; }, 5000));
    CHECK(wait_until([&] { return rb->hasRemoteService("big"); }, 5000));

    std::string big(1u << 20, 'x');  // 1 MiB
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('A' + (i % 26));
    }
    yymw::RpcResult r;
    CHECK(client->call(big, r, 5000));
    CHECK(r.ok());
    CHECK(r.value.size() == big.size() + 4);
    CHECK(r.value.compare(0, 4, "big:") == 0);
    CHECK(r.value.compare(4, big.size(), big) == 0);

    client->shutdown();
    server->shutdown();
    B.shutdown();
    A.shutdown();
}

// ============================================================================
// waitForService：消除“连接已建立但服务通告未到达”的首调竞态（DESIGN §8/§13.3）
// ============================================================================
TEST_CASE( "rpc e2e: waitForService readiness" )
{
    // ---- 本机：服务未注册 → 立即查询与短等待均为 false；注册后立即可见 ----
    yymw::Config cfg = yymw::Config::createDefault();
    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));

    auto client = mw->createRpcClient("svc-wait");
    CHECK(client != nullptr);
    CHECK(client->waitForService(0) == false);
    CHECK(client->waitForService(100) == false);

    auto server = mw->createRpcServer(
        "svc-wait", [](const std::string& r) { return "echo:" + r; });
    CHECK(server != nullptr);
    CHECK(client->waitForService(1000));  // 本机注册后立即可调用

    yymw::RpcResult r;
    CHECK(client->call("hi", r, 2000));
    CHECK(r.ok());
    CHECK(r.value == "echo:hi");

    client->shutdown();
    server->shutdown();
    mw->shutdown();

    // ---- 跨节点：等服务通告到达后再调用，首个跨机调用不再返回 NoService ----
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-rpc-wait";
    ca.node_name = "wait-A";
    ca.shm.mode = yymw::ShmMode::Disabled;
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    auto srv = A.createRpcServer(
        "svc-remote", [](const std::string& q) { return "pong:" + q; });
    CHECK(srv != nullptr);

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-rpc-wait";
    cb.node_name = "wait-B";
    cb.shm.mode = yymw::ShmMode::Disabled;
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));
    auto cli = B.createRpcClient("svc-remote");
    CHECK(cli != nullptr);

    // 关键断言：等服务就绪后，首个跨机调用必须成功（不再 NoService）
    CHECK(cli->waitForService(5000));
    yymw::RpcResult rr;
    CHECK(cli->call("first", rr, 2000));
    CHECK(rr.ok());
    CHECK(rr.value == "pong:first");

    cli->shutdown();
    srv->shutdown();
    B.shutdown();
    A.shutdown();
}
