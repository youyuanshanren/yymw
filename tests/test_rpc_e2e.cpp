// M5 e2e：自研 core 后端的 RPC 闭环验证（DESIGN §8/§13.7）。
//   Part 1  本节点服务：注册 + 同步/异步/RpcResult 重载，本机直调无网络
//   Part 2  跨节点 TCP：服务通告 → 同步调用 + call_async + RpcResult
//   Part 3  无服务：未提供的服务 → RpcStatus::NoService
//   Part 4  超时：handler 耗时 > 超时 → RpcStatus::Timeout
//   Part 5  并发：多线程同时发起调用，全部正确返回
//   Part 6  大载荷：≥1MB 请求/响应经 TCP 可靠通道原样往返
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "backend/core/core_backend.h"
#include "yymw/middleware.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_result.h"
#include "yymw/rpc_server.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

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

int main()
{
    // =================================================================
    // Part 1：本节点服务（本机直调，不经网络）
    // =================================================================
    {
        yymw::Config cfg = yymw::Config::create_default();
        cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cfg.node_name = "rpc-self";
        auto be = std::make_unique<yymw::CoreBackend>(cfg);
        yymw::CoreBackend* raw = be.get();
        yymw::Middleware mw(std::move(be));
        CHECK(mw.initialize(cfg));

        auto server = mw.create_rpc_server(
            "echo", [](const std::string& req) { return "echo:" + req; });
        CHECK(server != nullptr);

        auto client = mw.create_rpc_client("echo");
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
        client->call_async(
            "async", [&pr](const yymw::RpcResult& res) { pr.set_value(res.value); }, 2000);
        CHECK(fut.wait_for(2s) == std::future_status::ready);
        CHECK(fut.get() == "echo:async");

        (void)raw;
        client->shutdown();
        server->shutdown();
        mw.shutdown();
    }

    // =================================================================
    // Part 2：跨节点 TCP（A 提供服务，B 连接并调用）
    // =================================================================
    {
        yymw::Config ca = yymw::Config::create_default();
        ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        ca.node_name = "rpc-A";
        ca.listen_endpoint = "tcp/127.0.0.1:0";
        auto beA = std::make_unique<yymw::CoreBackend>(ca);
        yymw::CoreBackend* ra = beA.get();
        yymw::Middleware A(std::move(beA));
        CHECK(A.initialize(ca));
        CHECK(wait_until([&] { return ra->listen_port() != 0; }, 2000));
        const std::uint16_t portA = ra->listen_port();
        CHECK(portA != 0);

        auto server = A.create_rpc_server(
            "sum", [](const std::string& req) {
                // 约定：req = "a,b" → 返回 a+b
                auto c = req.find(',');
                long a = std::stol(req.substr(0, c));
                long b = std::stol(req.substr(c + 1));
                return std::to_string(a + b);
            });
        CHECK(server != nullptr);

        yymw::Config cb = yymw::Config::create_default();
        cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cb.node_name = "rpc-B";
        cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(portA);
        auto beB = std::make_unique<yymw::CoreBackend>(cb);
        yymw::CoreBackend* rb = beB.get();
        yymw::Middleware B(std::move(beB));
        CHECK(B.initialize(cb));

        // 等待服务通告（MSG_SVC_ADVERTISE）传播到 B
        CHECK(wait_until([&] { return rb->has_remote_service("sum"); }, 3000));

        auto client = B.create_rpc_client("sum");
        CHECK(client != nullptr);
        CHECK(client->call("2,3", 3000) == "5");

        yymw::RpcResult r;
        CHECK(client->call("10,20", r, 3000));
        CHECK(r.ok() && r.value == "30");

        std::promise<std::string> pr;
        auto fut = pr.get_future();
        client->call_async(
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

    // =================================================================
    // Part 3：无服务 → NoService
    // =================================================================
    {
        yymw::Config cfg = yymw::Config::create_default();
        cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cfg.node_name = "rpc-nosvc";
        auto be = std::make_unique<yymw::CoreBackend>(cfg);
        yymw::Middleware mw(std::move(be));
        CHECK(mw.initialize(cfg));
        auto client = mw.create_rpc_client("does/not/exist");
        CHECK(client != nullptr);
        yymw::RpcResult r;
        CHECK(!client->call("x", r, 1000));
        CHECK(r.status == yymw::RpcStatus::NoService);
        client->shutdown();
        mw.shutdown();
    }

    // =================================================================
    // Part 4：超时 → Timeout（跨节点，handler 慢于客户端超时）
    // =================================================================
    {
        yymw::Config ca = yymw::Config::create_default();
        ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        ca.node_name = "rpc-slow-A";
        ca.listen_endpoint = "tcp/127.0.0.1:0";
        auto beA = std::make_unique<yymw::CoreBackend>(ca);
        yymw::CoreBackend* ra = beA.get();
        yymw::Middleware A(std::move(beA));
        CHECK(A.initialize(ca));
        CHECK(wait_until([&] { return ra->listen_port() != 0; }, 2000));

        auto server = A.create_rpc_server("slow", [](const std::string& req) {
            std::this_thread::sleep_for(600ms);
            return "done:" + req;
        });
        CHECK(server != nullptr);

        yymw::Config cb = yymw::Config::create_default();
        cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cb.node_name = "rpc-slow-B";
        cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(ra->listen_port());
        auto beB = std::make_unique<yymw::CoreBackend>(cb);
        yymw::CoreBackend* rb = beB.get();
        yymw::Middleware B(std::move(beB));
        CHECK(B.initialize(cb));
        CHECK(wait_until([&] { return rb->has_remote_service("slow"); }, 3000));

        auto client = B.create_rpc_client("slow");
        CHECK(client != nullptr);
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

    // =================================================================
    // Part 5：并发调用（本节点服务，多线程同时发起）
    // =================================================================
    {
        yymw::Config cfg = yymw::Config::create_default();
        cfg.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cfg.node_name = "rpc-conc";
        auto be = std::make_unique<yymw::CoreBackend>(cfg);
        yymw::Middleware mw(std::move(be));
        CHECK(mw.initialize(cfg));
        auto server = mw.create_rpc_server(
            "id", [](const std::string& req) { return req; });
        auto client = mw.create_rpc_client("id");
        CHECK(server && client);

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

    // =================================================================
    // Part 6：大载荷（≥1MB 请求/响应经 TCP 原样往返）
    // =================================================================
    {
        yymw::Config ca = yymw::Config::create_default();
        ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        ca.node_name = "rpc-big-A";
        ca.listen_endpoint = "tcp/127.0.0.1:0";
        auto beA = std::make_unique<yymw::CoreBackend>(ca);
        yymw::CoreBackend* ra = beA.get();
        yymw::Middleware A(std::move(beA));
        CHECK(A.initialize(ca));
        CHECK(wait_until([&] { return ra->listen_port() != 0; }, 2000));

        // 服务端回显并附加前缀（响应同样为大载荷）
        auto server = A.create_rpc_server("big", [](const std::string& req) {
            return std::string("big:") + req;
        });
        CHECK(server != nullptr);

        yymw::Config cb = yymw::Config::create_default();
        cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
        cb.node_name = "rpc-big-B";
        cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(ra->listen_port());
        auto beB = std::make_unique<yymw::CoreBackend>(cb);
        yymw::CoreBackend* rb = beB.get();
        yymw::Middleware B(std::move(beB));
        CHECK(B.initialize(cb));
        CHECK(wait_until([&] { return rb->has_remote_service("big"); }, 3000));

        auto client = B.create_rpc_client("big");
        CHECK(client != nullptr);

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

    std::printf("test_rpc_e2e: OK\n");
    return 0;
}
