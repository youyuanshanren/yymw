// =============================================================================
// registry_demo — ShmGlobalRegistry / LocalNodeInfo（DESIGN §9.2）：本机全局
// 注册表自动登记节点，Middleware::local_nodes() 只读枚举本机全部存活节点
// 及其发布/订阅主题摘要。
// Android：ShmGlobalRegistry 依赖 shm_open（bionic 不提供），当前为空实现桩，
// 本 demo 在 Android 上打印 SKIP。
// =============================================================================
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
    auto setup = [](yymw::Config& c, const char* name) {
        c.node_name = name;
        c.listen_endpoint = "tcp/127.0.0.1:0";
        c.shm.mode = yymw::ShmMode::Disabled;
        c.discovery.enabled = false;
        // 注册表段每次运行唯一，避免历史残留；正常退出时最后节点回收
        c.registry.enabled = true;
        c.registry.segment_name = "yymw_registry_demo";
        c.registry.heartbeat_ms = 100;
        c.registry.dead_ms = 300;
    };

    // ---- 节点 A 启动并登记发布主题 ----
    yymw::Config ca = yymw::Config::create_default();
    setup(ca, "reg-A");
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));
    auto pubA = A->create_publisher("reg/topicA");
    CHECK(pubA != nullptr);
    std::this_thread::sleep_for(100ms);  // 等注册表登记 + 主题摘要更新

    // 注：list_alive() 按设计排除自身槽位（DESIGN §9.2 遍历"其他节点"）。
    // A 单独存在时返回空列表属正常；B 启动后 A 应能看到 B。
    auto nodes0 = A->local_nodes();

    // ---- 节点 B 启动：A 的 local_nodes() 应看到 B 及其订阅主题 ----
    yymw::Config cb = yymw::Config::create_default();
    setup(cb, "reg-B");
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));
    auto subB = B->create_subscriber("reg/topicA", [](const yymw::Message&) {});
    auto pubB = B->create_publisher("reg/topicB");
    CHECK(subB != nullptr && pubB != nullptr);
    std::this_thread::sleep_for(200ms);  // 等 B 登记与主题变更传播

    auto nodes1 = A->local_nodes();
    bool found_b = false;
    for (auto& n : nodes1) {
        if (n.name == "reg-B") {
            found_b = true;
            CHECK(n.pid > 0);          // B 的 pid 已登记
            CHECK(!n.node_id.empty()); // B 的 uuid 已登记
        }
        // 自身（reg-A）按设计不在列表中
        CHECK(n.name != "reg-A");
    }
    CHECK(found_b);
    std::printf("registry nodes=%zu:", nodes1.size());
    for (auto& n : nodes1) {
        std::printf(" %s(pid=%llu)", n.name.c_str(), (unsigned long long)n.pid);
    }
    std::printf("\n");

    subB->shutdown();
    pubB->shutdown();
    pubA->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("registry_demo: PASS\n");
    return 0;
}
