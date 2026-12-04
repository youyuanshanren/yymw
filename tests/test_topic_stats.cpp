// TopicStats e2e（DESIGN §3.3 / §13）：NodeStats::topics 逐主题
// published / received / dropped / dedup_dropped 计数正确。
// reassemble_timeouts 在订阅端重组器（mw 层），backend 侧恒为 0。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/stats.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

static constexpr std::uint16_t kPort = 17612;

using yymw::TopicStats;

static const TopicStats* find_topic(const std::vector<TopicStats>& v, const std::string& t)
{
    for (auto& s : v) {
        if (s.topic == t) {
            return &s;
        }
    }
    return nullptr;
}

int main()
{
    yymw::Config ca = yymw::Config::create_default();
    ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca.node_name = "ts-A";
    ca.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPort);
    ca.shm.mode = yymw::ShmMode::Disabled;
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));

    yymw::Config cb = yymw::Config::create_default();
    cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb.node_name = "ts-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    cb.shm.mode = yymw::ShmMode::Disabled;
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    std::atomic<int> recv_a{0}, recv_b{0};
    auto subA = B->create_subscriber("ts/a", [&](const yymw::Message&) {
        recv_a.fetch_add(1);
    });
    auto subB = B->create_subscriber("ts/b", [&](const yymw::Message&) {
        recv_b.fetch_add(1);
    });
    CHECK(subA != nullptr && subB != nullptr);
    auto pubA = A->create_publisher("ts/a");
    auto pubB = A->create_publisher("ts/b");
    auto pubC = A->create_publisher("ts/c");  // B 未订阅：仅发布计数
    CHECK(pubA != nullptr && pubB != nullptr && pubC != nullptr);

    // 等建连 + SUB 传播
    bool conn = false;
    for (int i = 0; i < 200 && !conn; ++i) {
        conn = A->stats().peers_connected >= 1;
        std::this_thread::sleep_for(10ms);
    }
    CHECK(conn);
    std::this_thread::sleep_for(200ms);

    for (int i = 0; i < 10; ++i) {
        CHECK(pubA->publish("a" + std::to_string(i)));
    }
    for (int i = 0; i < 5; ++i) {
        CHECK(pubB->publish("b" + std::to_string(i)));
    }
    CHECK(pubC->publish("c1"));  // 无订阅者：published 计数仍应累加
    CHECK(pubC->publish("c2"));
    CHECK(A->flush(1000));

    for (int i = 0; i < 200 && (recv_a.load() < 10 || recv_b.load() < 5); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(recv_a.load() == 10);
    CHECK(recv_b.load() == 5);

    // 发布端逐主题计数
    auto sa = A->stats();
    CHECK(sa.topics.size() >= 3);
    const TopicStats* ta = find_topic(sa.topics, "ts/a");
    const TopicStats* tb = find_topic(sa.topics, "ts/b");
    const TopicStats* tc = find_topic(sa.topics, "ts/c");
    CHECK(ta != nullptr && ta->published == 10 && ta->received == 0);
    CHECK(tb != nullptr && tb->published == 5 && tb->received == 0);
    CHECK(tc != nullptr && tc->published == 2 && tc->received == 0);
    std::printf("A topics: ts/a pub=%llu recv=%llu | ts/b pub=%llu | ts/c pub=%llu\n",
                (unsigned long long)ta->published, (unsigned long long)ta->received,
                (unsigned long long)tb->published, (unsigned long long)tc->published);

    // 订阅端逐主题计数
    auto sb = B->stats();
    const TopicStats* ba = find_topic(sb.topics, "ts/a");
    const TopicStats* bb = find_topic(sb.topics, "ts/b");
    CHECK(ba != nullptr && ba->received == 10);
    CHECK(bb != nullptr && bb->received == 5);
    std::printf("B topics: ts/a recv=%llu | ts/b recv=%llu\n",
                (unsigned long long)ba->received, (unsigned long long)bb->received);

    subA->shutdown();
    subB->shutdown();
    pubA->shutdown();
    pubB->shutdown();
    pubC->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("test_topic_stats: OK\n");
    return 0;
}
