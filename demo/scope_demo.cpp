// =============================================================================
// scope_demo — 发布范围 PubScope（topic 级静态契约，创建时声明、运行期不变）：
//   同机双节点演示 4 个常用具名组合的行为差异：
//     - All（默认，等价旧签名）        ：本进程 + 同机 + 跨网络，全部可见
//     - LocalAndHost（本机闭环）       ：同机可见、绝不出网
//     - LocalOnly（仅本进程）          ：同机对端也收不到
//     - RemoteOnly（仅出网）           ：同机与本进程都收不到
//   以及 discovery.scope=local 形态：Remote 位合法（跨设备数据经 router 链）。
// =============================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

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
    while (std::chrono::steady_clock::now() - t0 <
           std::chrono::milliseconds(timeout_ms)) {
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
    // ---- 节点 A（发布）与 B（订阅）零配置同机建连 ----
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-demo-scope";
    ca.node_name = "scope-A";
    auto A = std::make_unique<yymw::Middleware>(
        std::make_unique<yymw::CoreBackend>(ca));
    CHECK(A->initialize(ca));

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-demo-scope";
    cb.node_name = "scope-B";
    auto B = std::make_unique<yymw::Middleware>(
        std::make_unique<yymw::CoreBackend>(cb));
    CHECK(B->initialize(cb));

    std::atomic<int> got_all{0};
    std::atomic<int> got_lah{0};
    std::atomic<int> got_lo{0};
    std::atomic<int> got_ro{0};

    auto mk_sub = [](yymw::Middleware& mw, const char* topic,
                     std::atomic<int>& counter) {
        return mw.createSubscriber(
            topic,
            [&counter](const yymw::Message&) { counter.fetch_add(1); });
    };
    auto sub_all = mk_sub(*B, "scope/all", got_all);
    auto sub_lah = mk_sub(*B, "scope/localandhost", got_lah);
    auto sub_lo = mk_sub(*B, "scope/localonly", got_lo);
    auto sub_ro = mk_sub(*B, "scope/remoteonly", got_ro);
    CHECK(sub_all && sub_lah && sub_lo && sub_ro);

    // 等订阅通告到达 A（后续 scope 过滤建立在建连之上）：先等 A/B 建连
    //（注册表 autoconn 周期扫描 + SUB 重放），再发布——消息不排队，建连前
    // 发布会丢失。
    auto wait_connected = [&]() {
        return wait_until([&] { return A->stats().peers_connected >= 1; },
                          8000);
    };

    // ---- 1) 默认参数 = All：同机可见（向后兼容）----
    {
        auto pub = A->createPublisher("scope/all");  // 不传 scope，等价 All
        CHECK(pub != nullptr);
        CHECK(wait_connected());
        for (int i = 0; i < 5; ++i) {
            CHECK(pub->publish("hello"));
        }
        CHECK(wait_until([&] { return got_all.load() >= 5; }, 8000));
        std::printf("[1] default(All)          : B received %d/5  (ok)\n",
                    got_all.load());
        pub->shutdown();
    }

    // ---- 2) LocalAndHost：同机可见 ----
    {
        auto pub = A->createPublisher("scope/localandhost",
                                      yymw::PubScope::LocalAndHost);
        CHECK(pub != nullptr);
        // A/B 已在 [1] 建连（同一条 TCP），SUB 重放已到位
        for (int i = 0; i < 5; ++i) {
            CHECK(pub->publish("lah"));
        }
        CHECK(wait_until([&] { return got_lah.load() >= 5; }, 8000));
        std::printf("[2] LocalAndHost          : B received %d/5  (ok)\n",
                    got_lah.load());
        pub->shutdown();
    }

    // ---- 3) LocalOnly：同机对端收不到 ----
    {
        auto pub = A->createPublisher("scope/localonly",
                                      yymw::PubScope::LocalOnly);
        CHECK(pub != nullptr);
        for (int i = 0; i < 5; ++i) {
            CHECK(pub->publish("lo"));
        }
        std::this_thread::sleep_for(400ms);
        std::printf("[3] LocalOnly             : B received %d/5  (expect 0)\n",
                    got_lo.load());
        CHECK(got_lo.load() == 0);
        pub->shutdown();
    }

    // ---- 4) RemoteOnly：同机对端与本进程都收不到 ----
    {
        std::atomic<int> local{0};
        auto lsub = A->createSubscriber(
            "scope/remoteonly",
            [&local](const yymw::Message&) { local.fetch_add(1); });
        CHECK(lsub != nullptr);
        auto pub = A->createPublisher("scope/remoteonly",
                                      yymw::PubScope::RemoteOnly);
        CHECK(pub != nullptr);
        for (int i = 0; i < 5; ++i) {
            CHECK(pub->publish("ro"));
        }
        std::this_thread::sleep_for(400ms);
        std::printf(
            "[4] RemoteOnly             : B received %d/5, A-local %d/5 "
            "(expect 0, 0)\n",
            got_ro.load(),
            local.load());
        CHECK(got_ro.load() == 0);
        CHECK(local.load() == 0);
        lsub->shutdown();
        pub->shutdown();
    }

    // ---- 5) discovery.scope=local 形态：Remote 位合法（经 router 链）----
    {
        yymw::Config cf = yymw::Config::createDefault();
        cf.registry.segment_name = "yymw-demo-scope-failfast";
        cf.node_name = "scope-C";
        cf.discovery.scope = "local";
        auto C = std::make_unique<yymw::Middleware>(
            std::make_unique<yymw::CoreBackend>(cf));
        CHECK(C->initialize(cf));
        // scope=local 形态下跨设备数据可经 router 链投递，Remote 位合法
        auto remote_pub = C->createPublisher("scope/scplocal",
                                            yymw::PubScope::All);
        auto ok = C->createPublisher("scope/ok",
                                     yymw::PubScope::LocalAndHost);
        std::printf("[5] scope=local            : All -> %s, "
                    "LocalAndHost -> %s (both ok)\n",
                    remote_pub != nullptr ? "created (ok)" : "nullptr (BUG)",
                    ok != nullptr ? "created (ok)" : "nullptr (BUG)");
        CHECK(remote_pub != nullptr);
        CHECK(ok != nullptr);
        if (ok) {
            ok->shutdown();
        }
        if (remote_pub) {
            remote_pub->shutdown();
        }
        C->shutdown();
    }

    sub_all->shutdown();
    sub_lah->shutdown();
    sub_lo->shutdown();
    sub_ro->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("scope_demo: all checks passed\n");
    return 0;
}
