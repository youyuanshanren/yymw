// =============================================================================
// rpc_demo — RpcServer / RpcClient / RpcResult（DESIGN §8）
//   同步调用、携带错误码调用（区分 Timeout / NoService / PeerError）、
//   异步调用、并发在飞请求。
//   跨机版本见 comm_demo（两端只提供自己的服务，成功即跨机 RPC）。
// =============================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "yymw/middleware.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_result.h"
#include "yymw/rpc_server.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

static constexpr std::uint16_t kPort = 17603;

int main()
{
    // ---- 服务节点 A ----
    yymw::Config ca = yymw::Config::create_default();
    ca.node_name = "rpc-A";
    ca.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPort);
    ca.shm.mode = yymw::ShmMode::Disabled;
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));

    // 慢 echo：sleep 250ms 后应答（用于超时语义验证）
    auto server = A->create_rpc_server("echo", [](const std::string& req) {
        if (req == "slow") {
            std::this_thread::sleep_for(250ms);
        }
        return "echo:" + req;
    });
    CHECK(server != nullptr);

    // ---- 客户端节点 B ----
    yymw::Config cb = yymw::Config::create_default();
    cb.node_name = "rpc-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    cb.shm.mode = yymw::ShmMode::Disabled;
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    auto client = B->create_rpc_client("echo");
    auto client_nosvc = B->create_rpc_client("no-such-service");
    CHECK(client != nullptr && client_nosvc != nullptr);
    std::this_thread::sleep_for(500ms);  // 等建连 + 服务通告传播

    // ---- 同步调用 + 错误码结果 ----
    {
        yymw::RpcResult r;
        CHECK(client->call("hello-1", r, 2000));
        CHECK(r.ok());
        CHECK(r.value == "echo:hello-1");
    }

    // ---- 异步调用 ----
    {
        std::atomic<bool> done{false};
        std::string reply;
        client->call_async("hello-2", [&](const yymw::RpcResult& r) {
            if (r.ok()) {
                reply = r.value;
            }
            done.store(true);
        });
        for (int i = 0; i < 100 && !done.load(); ++i) {
            std::this_thread::sleep_for(10ms);
        }
        CHECK(done.load());
        CHECK(reply == "echo:hello-2");
    }

    // ---- 超时：handler 250ms > 超时 100ms → Timeout 错误码 ----
    {
        yymw::RpcResult r;
        CHECK(!client->call("slow", r, 100));
        CHECK(r.status == yymw::RpcStatus::Timeout);
        std::printf("timeout semantics: status=%d error=%s\n",
                    static_cast<int>(r.status), r.error.c_str());
    }

    // ---- 无服务：未通告的服务 → NoService（或 Timeout，取决于通告时机）----
    {
        yymw::RpcResult r;
        CHECK(!client_nosvc->call("any", r, 500));
        CHECK(r.status == yymw::RpcStatus::NoService || r.status == yymw::RpcStatus::Timeout);
        std::printf("no-service semantics: status=%d\n", static_cast<int>(r.status));
    }

    // ---- 并发在飞：4 个请求同时发出，全部成功 ----
    {
        std::atomic<int> ok{0};
        for (int i = 0; i < 4; ++i) {
            client->call_async("par-" + std::to_string(i), [&ok](const yymw::RpcResult& r) {
                if (r.ok() && r.value.rfind("echo:par-", 0) == 0) {
                    ok.fetch_add(1);
                }
            });
        }
        for (int i = 0; i < 200 && ok.load() < 4; ++i) {
            std::this_thread::sleep_for(10ms);
        }
        CHECK(ok.load() == 4);
    }

    client->shutdown();
    client_nosvc->shutdown();
    server->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("rpc_demo: PASS\n");
    return 0;
}
