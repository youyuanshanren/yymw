// =============================================================================
// qos_demo — QoS 配置（DESIGN §5.5）：cfg.qos_default（全局默认）、topic 级规则
// （cfg.qos_topics）、发布统计与可靠通道丢帧审计。
// 说明：单次发布覆盖 QosOverride 与优先级/ deadline 队列调度为内部组件，
// 其确定性验证见 tests/test_qos.cpp；本 demo 验证公开配置面端到端生效。
// =============================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/qos.h"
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
    // ---- 全局默认 QoS：depth / priority / reliable ----
    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "qos-node";
    cfg.qos_default.reliability = yymw::Reliability::Reliable;
    cfg.qos_default.history = yymw::HistoryKind::KeepLast;
    cfg.qos_default.depth = 64;
    cfg.qos_default.priority = 5;

    // ---- topic 级规则：控制面 topic 高优先级 ----
    yymw::QosTopicRule rule;
    rule.pattern = "qos/control/**";
    rule.has_reliability = true;
    rule.reliability = yymw::Reliability::Reliable;
    rule.priority = 1;  // 0 最高 ~ 9 最低
    rule.depth = 128;
    cfg.qos_topics.push_back(rule);

    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));

    std::atomic<int> recv{0};
    auto sub = mw->create_subscriber("qos/control/cmd", [&](const yymw::Message& m) {
        (void)m;
        recv.fetch_add(1);
    });
    CHECK(sub != nullptr);
    auto pub = mw->create_publisher("qos/control/cmd");
    CHECK(pub != nullptr);

    // 突发 depth 上限内消息，KeepLast 队列正常消化
    for (int i = 0; i < 100; ++i) {
        CHECK(pub->publish("cmd-" + std::to_string(i)));
    }
    for (int i = 0; i < 200 && recv.load() < 100; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(recv.load() == 100);  // Reliable 有序通道：不丢不重

    // ---- 发布者统计与丢帧审计 ----
    CHECK(mw->flush(1000));
    CHECK(pub->published_count() == 100);
    CHECK(pub->alloc_failures() == 0);
    auto st = mw->stats();
    CHECK(st.net_dropped == 0);  // 可靠通道零丢帧，指标可核对（DESIGN §13.2）
    std::printf("stats: published=%llu net_dropped=%llu\n",
                (unsigned long long)pub->published_count(),
                (unsigned long long)st.net_dropped);

    sub->shutdown();
    pub->shutdown();
    mw->shutdown();
    std::printf("qos_demo: PASS\n");
    return 0;
}
