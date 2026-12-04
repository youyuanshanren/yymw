// =============================================================================
// hello_pubsub — Middleware / Publisher / Subscriber / Message / NodeStats 基础
// 验证（DESIGN §4）：同进程精确收发、通配符订阅（zenoh 风格 * / ** / #）、
// Message 元数据（topic / seq / transport / msg_id）、拷贝语义、flush + stats。
// 自校验：全部断言通过打印 PASS 并返回 0。
// =============================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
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
    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "hello-node";
    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));
    CHECK(mw->is_initialized());
    CHECK(std::string(mw->backend_name()) == "core");

    // ---- 精确 topic：50 条有序送达，无重复 ----
    std::atomic<int> exact_recv{0};
    std::string first_topic, first_transport;
    std::uint64_t first_seq = 0, last_seq = 0;
    auto sub = mw->create_subscriber("hello/topic", [&](const yymw::Message& m) {
        if (exact_recv.load() == 0) {
            first_topic = m.topic();
            first_transport = m.transport();
            first_seq = m.seq();
        }
        last_seq = m.seq();
        exact_recv.fetch_add(1);
    });
    CHECK(sub != nullptr);
    auto pub = mw->create_publisher("hello/topic");
    CHECK(pub != nullptr);
    for (int i = 0; i < 50; ++i) {
        CHECK(pub->publish("m" + std::to_string(i)));
    }
    for (int i = 0; i < 100 && exact_recv.load() < 50; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(exact_recv.load() == 50);          // 精确送达，无重复
    CHECK(first_topic == "hello/topic");     // Message::topic()：实际主题名
    CHECK(!first_transport.empty());         // Message::transport()：到达通道
    CHECK(last_seq >= first_seq + 49);       // Message::seq()：单调递增序号

    // ---- 通配符订阅：* 恰好一层，** 任意层 ----
    // 注意：回调内不要使用含 return 的 CHECK 宏（会改变 lambda 返回类型推导）。
    std::atomic<int> wc_star{0}, wc_multi{0};
    std::atomic<bool> wc_topic_ok{true};
    auto sub_star = mw->create_subscriber("veh/*/speed", [&](const yymw::Message& m) {
        wc_star.fetch_add(1);
        if (m.topic() != "veh/front/speed" && m.topic() != "veh/rear/speed") {
            wc_topic_ok.store(false);
        }
    });
    auto sub_multi = mw->create_subscriber("veh/**", [&](const yymw::Message&) {
        wc_multi.fetch_add(1);
    });
    CHECK(sub_star != nullptr && sub_multi != nullptr);
    auto pub_f = mw->create_publisher("veh/front/speed");
    auto pub_r = mw->create_publisher("veh/rear/speed");
    auto pub_d = mw->create_publisher("veh/front/camera/depth");  // 只有 ** 能命中
    CHECK(pub_f && pub_r && pub_d);
    pub_f->publish("1.0");
    pub_r->publish("2.0");
    pub_d->publish("depth");
    for (int i = 0; i < 100 && (wc_star.load() < 2 || wc_multi.load() < 3); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(wc_star.load() == 2);   // a/* 不匹配多层
    CHECK(wc_multi.load() == 3);  // a/** 匹配任意层（含一层）
    CHECK(wc_topic_ok.load());    // 通配回调内 topic() 元数据正确

    // ---- Message 拷贝语义：拷贝后共享底层缓冲，仍可读 ----
    yymw::Message kept;
    std::atomic<bool> captured{false};
    auto sub_keep = mw->create_subscriber("keep/topic", [&](const yymw::Message& m) {
        kept = m;  // 拷贝
        captured.store(true);
    });
    CHECK(sub_keep != nullptr);
    auto pub_keep = mw->create_publisher("keep/topic");
    CHECK(pub_keep != nullptr);
    pub_keep->publish("payload-42");
    for (int i = 0; i < 100 && !captured.load(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(captured.load());
    CHECK(kept.valid());
    CHECK(std::string(static_cast<const char*>(kept.data()), kept.size()) == "payload-42");

    // ---- flush + stats（含主题级指标 TopicStats，DESIGN §3.3）----
    CHECK(mw->flush(1000));
    auto st = mw->stats();
    CHECK(!st.node_id.empty());   // 节点级指标可见
    bool ts_found = false;
    for (auto& t : st.topics) {
        if (t.topic == "hello/topic") {
            ts_found = true;
            CHECK(t.published == 50);   // 逐主题发布计数
            CHECK(t.received == 50);    // 逐主题接收计数
            CHECK(t.dropped == 0 && t.dedup_dropped == 0);
        }
    }
    CHECK(ts_found);
    CHECK(pub->published_count() == 50);
    CHECK(sub->received_count() >= 50);
    std::printf("stats: node=%s topics=%zu published=%llu received=%llu\n", st.node_id.c_str(),
                st.topics.size(), (unsigned long long)pub->published_count(),
                (unsigned long long)sub->received_count());

    // ---- 收尾顺序：先组件 shutdown，再 Middleware shutdown（DESIGN §4.1）----
    sub->shutdown();
    sub_star->shutdown();
    sub_multi->shutdown();
    sub_keep->shutdown();
    pub->shutdown();
    pub_f->shutdown();
    pub_r->shutdown();
    pub_d->shutdown();
    pub_keep->shutdown();
    mw->shutdown();

    std::printf("hello_pubsub: PASS\n");
    return 0;
}
