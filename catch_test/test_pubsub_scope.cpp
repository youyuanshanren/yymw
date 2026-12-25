// 发布范围（PubScope）e2e：topic 级静态契约——创建时声明、生命周期内不变。
// 同机双节点（A 发布 / B 订阅）验证：
//   1. 默认参数（不传 scope）等价 All：同机订阅者正常收齐（向后兼容）；
//   2. LocalOnly：发布不触达同机对端，B 收不到（且 A 注册表槽不通告该 pub）；
//   3. RemoteOnly：本机进程内订阅者收不到，同机对端也收不到（Host 位关闭）；
//   4. fail fast：discovery.scope="local" 全局形态下声明 Remote 位 → 创建失败。
//   5. 类型化发布者：LocalAndHost 挂 LocalBus + 字节后端；LocalOnly 仅本地。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

namespace {
struct Collector
{
    mutable std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;

    void operator()(const yymw::Message& msg)
    {
        std::string s(static_cast<const char*>(msg.data()), msg.size());
        {
            std::lock_guard<std::mutex> lk(m);
            got.push_back(std::move(s));
        }
        cv.notify_all();
    }

    std::size_t count() const
    {
        std::lock_guard<std::mutex> lk(m);
        return got.size();
    }
};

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

// 同机双节点夹具：B 订阅 topic。连接等待由测试体按需进行（LocalOnly/
// RemoteOnly 发布不参与同机建连，本来就不应等待）。
struct ScopeFixture
{
    std::unique_ptr<yymw::CoreBackend> beA;
    std::unique_ptr<yymw::CoreBackend> beB;
    std::unique_ptr<yymw::Middleware> A;
    std::unique_ptr<yymw::Middleware> B;
    Collector col;
    std::unique_ptr<yymw::Subscriber> sub;

    ScopeFixture(const std::string& topic, const std::string& reg_name)
    {
        yymw::Config ca = yymw::Config::createDefault();
        ca.registry.segment_name = reg_name;
        ca.node_name = "scope-node-A";
        beA = std::make_unique<yymw::CoreBackend>(ca);
        A = std::make_unique<yymw::Middleware>(std::move(beA));
        CHECK(A->initialize(ca));

        yymw::Config cb = yymw::Config::createDefault();
        cb.registry.segment_name = reg_name;
        cb.node_name = "scope-node-B";
        beB = std::make_unique<yymw::CoreBackend>(cb);
        B = std::make_unique<yymw::Middleware>(std::move(beB));
        CHECK(B->initialize(cb));

        sub = B->createSubscriber(
            topic, [this](const yymw::Message& m) { col(m); });
        CHECK(sub != nullptr);
    }

    // 等待 A 与 B 建连（注册表 autoconn 周期扫描，心跳 1s），再多留一点
    // 时间给 SUB 通告传播到 A。
    bool wait_connected()
    {
        if ( !wait_until(
                 [&] { return A->stats().peers_connected >= 1; }, 8000 ) )
        {
            return false;
        }
        std::this_thread::sleep_for( 200ms );
        return true;
    }

    ~ScopeFixture()
    {
        if (sub) {
            sub->shutdown();
        }
        B->shutdown();
        A->shutdown();
    }
};
}  // namespace

TEST_CASE("pubsub scope: default parameter equals legacy All behaviour")
{
    ScopeFixture fx("scope/default", "yymw-test-scope-default");
    auto pub = fx.A->createPublisher("scope/default");
    REQUIRE(pub != nullptr);
    CHECK(fx.wait_connected());
    const int N = 10;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("d-" + std::to_string(i)));
    }
    CHECK(wait_until([&] { return fx.col.count() >= N; }, 5000));
    CHECK(fx.col.count() == static_cast<std::size_t>(N));
    pub->shutdown();
}

TEST_CASE("pubsub scope: LocalOnly invisible to same-host peer")
{
    ScopeFixture fx("scope/localonly", "yymw-test-scope-localonly");
    auto pub = fx.A->createPublisher("scope/localonly",
                                     yymw::PubScope::LocalOnly);
    REQUIRE(pub != nullptr);
    // LocalOnly 不通告注册表 pub → 不触发同机建连；等 autoconn 一个周期
    // 确认 A 未与 B 建连，再发布
    std::this_thread::sleep_for(1500ms);
    CHECK(fx.A->stats().peers_connected == 0);
    const int N = 10;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("lo-" + std::to_string(i)));
    }
    // LocalOnly：同机订阅者不应收到；等一小段确认静默
    std::this_thread::sleep_for(400ms);
    CHECK(fx.col.count() == 0);
    pub->shutdown();
}

TEST_CASE("pubsub scope: RemoteOnly skips same-host peer and local subs")
{
    ScopeFixture fx("scope/remoteonly", "yymw-test-scope-remoteonly");
    // A 进程内的字节订阅者（本机直投路径）
    Collector local_col;
    auto local_sub = fx.A->createSubscriber(
        "scope/remoteonly",
        [&local_col](const yymw::Message& m) { local_col(m); });
    REQUIRE(local_sub != nullptr);

    auto pub = fx.A->createPublisher("scope/remoteonly",
                                     yymw::PubScope::RemoteOnly);
    REQUIRE(pub != nullptr);
    std::this_thread::sleep_for(1500ms);
    CHECK(fx.A->stats().peers_connected == 0);
    const int N = 10;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("ro-" + std::to_string(i)));
    }
    std::this_thread::sleep_for(400ms);
    // RemoteOnly：无 Host 位 → 同机对端 B 收不到；无 InProc 位 → 本机也收不到
    CHECK(fx.col.count() == 0);
    CHECK(local_col.count() == 0);
    local_sub->shutdown();
    pub->shutdown();
}

TEST_CASE("pubsub scope: LocalAndHost reaches same-host peer")
{
    ScopeFixture fx("scope/localandhost", "yymw-test-scope-lah");
    auto pub = fx.A->createPublisher("scope/localandhost",
                                     yymw::PubScope::LocalAndHost);
    REQUIRE(pub != nullptr);
    CHECK(fx.wait_connected());
    const int N = 10;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("lah-" + std::to_string(i)));
    }
    CHECK(wait_until([&] { return fx.col.count() >= N; }, 5000));
    CHECK(fx.col.count() == static_cast<std::size_t>(N));
    pub->shutdown();
}

TEST_CASE("pubsub scope: Remote bit legal under discovery.scope=local (router chain)")
{
    // discovery.scope=local 形态下跨设备数据经 router 链投递，Remote 位合法：
    // 创建必须成功（router chain e2e 依赖此语义，曾误判为冲突）。
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-scope-scplocal";
    ca.node_name = "scope-node-scplocal";
    ca.discovery.scope = "local";
    auto A = std::make_unique<yymw::Middleware>(std::make_unique<yymw::CoreBackend>(ca));
    CHECK(A->initialize(ca));

    auto pub_remote = A->createPublisher("scope/scplocal",
                                          yymw::PubScope::All);
    CHECK(pub_remote != nullptr);
    auto pub_ok = A->createPublisher("scope/ok",
                                     yymw::PubScope::LocalAndHost);
    CHECK(pub_ok != nullptr);
    pub_ok->shutdown();
    pub_remote->shutdown();
    A->shutdown();
}

TEST_CASE("pubsub scope: typed publisher honours scope bits")
{
    struct Item
    {
        int v = 0;
    };

    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-scope-typed";
    ca.node_name = "scope-node-typed";
    auto A = std::make_unique<yymw::Middleware>(std::make_unique<yymw::CoreBackend>(ca));
    CHECK(A->initialize(ca));

    std::atomic<int> got_all{0};
    std::atomic<int> got_local{0};

    auto tsub = A->subscribe<Item>(
        "scope/typed/all",
        [&](std::shared_ptr<const Item> p) {
            if (p) {
                got_all.fetch_add(1);
            }
        });
    REQUIRE(static_cast<bool>(tsub));

    auto tsub2 = A->subscribe<Item>(
        "scope/typed/local",
        [&](std::shared_ptr<const Item> p) {
            if (p) {
                got_local.fetch_add(1);
            }
        });
    REQUIRE(static_cast<bool>(tsub2));

    // All：挂 LocalBus + 字节后端
    auto pub_all = A->createTypedPublisher<Item>(
        "scope/typed/all", yymw::PubScope::All);
    REQUIRE(pub_all != nullptr);
    auto p = std::make_shared<const Item>(Item{42});
    CHECK(pub_all->publish(p));
    CHECK(wait_until([&] { return got_all.load() >= 1; }, 3000));

    // LocalOnly：仅本地（等价 createLocalPublisher）
    auto pub_local = A->createTypedPublisher<Item>(
        "scope/typed/local", yymw::PubScope::LocalOnly);
    REQUIRE(pub_local != nullptr);
    auto p2 = std::make_shared<const Item>(Item{7});
    CHECK(pub_local->publish(p2));
    CHECK(wait_until([&] { return got_local.load() >= 1; }, 3000));

    // 缺 InProc 位：类型化发布者必须挂 LocalBus → 创建失败
    auto pub_bad = A->createTypedPublisher<Item>(
        "scope/typed/bad", yymw::PubScope::RemoteOnly);
    CHECK(pub_bad == nullptr);

    A->shutdown();
}
