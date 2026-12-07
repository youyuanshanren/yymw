// QoS 调度单测（DESIGN §5.5）：优先级/同级 FIFO、depth KeepLast/KeepAll、
// deadline/lifespan 丢弃、三级 QoS 合并。全部用手动模式 + 注入时钟保证确定性。
#include <string>
#include <vector>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "peer_send_queue.h"
#include "qos_scheduler.h"
#include "transport/itransport.h"

using namespace yymw;
using namespace yymw::core;

// 记录发送顺序的假传输
class FakeTransport : public ITransport
{
public:
    TransportKind kind() const override { return TransportKind::Tcp; }
    bool is_reliable() const override { return true; }
    bool send_to_node(const std::string&, const std::string& bytes) override
    {
        sent.push_back(bytes);
        return ok;
    }
    void shutdown() override {}
    std::vector<std::string> sent;
    bool ok = true;
};

TEST_CASE( "qos: priority + same-level FIFO ordering" )
{
    std::vector<std::string> order;
    PeerSendQueue::Config c;
    c.manual = true;
    c.depth = 100;
    PeerSendQueue q([&](const std::string& b) {
        order.push_back(b);
        return true;
    }, c);
    q.push(5, "b5a", 0, 0, 1000);
    q.push(1, "hi1", 0, 0, 1000);
    q.push(5, "b5b", 0, 0, 1000);
    q.push(9, "lo9", 0, 0, 1000);
    q.push(1, "hi2", 0, 0, 1000);
    while (q.drain_one(1000)) {}
    // 期望：priority 1 先(FIFO hi1,hi2)，再 5(b5a,b5b)，再 9
    CHECK(order.size() == 5);
    CHECK(order[0] == "hi1");
    CHECK(order[1] == "hi2");
    CHECK(order[2] == "b5a");
    CHECK(order[3] == "b5b");
    CHECK(order[4] == "lo9");
    CHECK(q.snapshot_stats().sent == 5);
}

TEST_CASE( "qos: depth KeepLast drops oldest keeps newest" )
{
    std::vector<std::string> order;
    PeerSendQueue::Config c;
    c.manual = true;
    c.depth = 3;
    c.history = yymw::HistoryKind::KeepLast;
    PeerSendQueue q([&](const std::string& b) {
        order.push_back(b);
        return true;
    }, c);
    for (int i = 1; i <= 5; ++i) {
        q.push(5, std::to_string(i), 0, 0, 1000 + i);  // 递增时间戳
    }
    CHECK(q.size() == 3);
    CHECK(q.snapshot_stats().dropped_depth == 2);
    while (q.drain_one(1000)) {}
    std::vector<std::string> expected{"3", "4", "5"};
    CHECK(order == expected);
}

TEST_CASE( "qos: depth KeepAll drops new when full" )
{
    PeerSendQueue::Config c;
    c.manual = true;
    c.depth = 2;
    c.history = yymw::HistoryKind::KeepAll;
    c.block_on_full = false;
    PeerSendQueue q([](const std::string&) { return true; }, c);
    CHECK(q.push(5, "a", 0, 0, 1000));
    CHECK(q.push(5, "b", 0, 0, 1000));
    CHECK(!q.push(5, "c", 0, 0, 1000));  // 满，丢新帧
    CHECK(q.size() == 2);
    CHECK(q.snapshot_stats().dropped_depth == 1);
}

TEST_CASE( "qos: deadline drop and lifespan expiry" )
{
    // deadline：入队超期未发出丢弃并计数
    {
        std::vector<std::string> order;
        PeerSendQueue::Config c;
        c.manual = true;
        c.depth = 10;
        PeerSendQueue q([&](const std::string& b) {
            order.push_back(b);
            return true;
        }, c);
        q.push(5, "late", 50, 0, 1000);   // deadline 50ms
        q.push(5, "ok", 0, 0, 1000);
        CHECK(q.drain_one(1100));          // 处理 late → 丢弃
        CHECK(q.drain_one(1100));          // 处理 ok → 发送
        CHECK(order.size() == 1);
        CHECK(order[0] == "ok");
        CHECK(q.snapshot_stats().dropped_deadline == 1);
    }

    // lifespan：存活期过期不再投递
    {
        std::vector<std::string> order;
        PeerSendQueue::Config c;
        c.manual = true;
        c.depth = 10;
        PeerSendQueue q([&](const std::string& b) {
            order.push_back(b);
            return true;
        }, c);
        q.push(5, "gone", 0, 100, 1000);   // lifespan 100ms，无 deadline
        CHECK(q.drain_one(1200));           // 过期
        CHECK(order.empty());
        CHECK(q.snapshot_stats().dropped_lifespan == 1);
    }
}

TEST_CASE( "qos: send failure counted as failed" )
{
    PeerSendQueue::Config c;
    c.manual = true;
    c.depth = 10;
    PeerSendQueue q([](const std::string&) { return false; }, c);
    q.push(5, "x", 0, 0, 1000);
    q.drain_one(1000);
    CHECK(q.snapshot_stats().failed == 1);
}

TEST_CASE( "qos: three-level merge and enqueue via scheduler" )
{
    // QosScheduler 三级合并
    {
        QosConfig def;
        def.priority = 5;
        def.depth = 64;
        def.reliability = yymw::Reliability::Reliable;
        std::vector<yymw::QosTopicRule> rules;
        yymw::QosTopicRule r;
        r.pattern = "ctrl/**";
        r.priority = 1;
        r.deadline_ms = 100;
        r.has_reliability = true;
        r.reliability = yymw::Reliability::BestEffort;
        rules.push_back(r);
        QosScheduler sched(def, rules);

        auto a = sched.resolve("sensor/temp");   // 无规则命中 → 默认
        CHECK(a.priority == 5);
        CHECK(a.reliability == yymw::Reliability::Reliable);

        auto b = sched.resolve("ctrl/move");       // 命中规则
        CHECK(b.priority == 1);
        CHECK(b.deadline_ms == 100);
        CHECK(b.reliability == yymw::Reliability::BestEffort);

        yymw::QosOverride ov;
        ov.set_priority(9).set_deadline(500);       // 覆盖优先于规则
        auto cc = sched.resolve("ctrl/move", &ov);
        CHECK(cc.priority == 9);
        CHECK(cc.deadline_ms == 500);
        CHECK(cc.reliability == yymw::Reliability::BestEffort);  // override 未含 reliability → 沿用规则值
    }

    // QosScheduler 入队经队列 → 绑定传输发出
    {
        QosConfig def;
        def.depth = 8;
        FakeTransport t;
        QosScheduler sched(def, {});
        sched.use_manual_peers(true);
        sched.attach_peer("nodeA", &t);
        CHECK(sched.has_peer("nodeA"));
        CHECK(sched.enqueue("nodeA", "sensor/temp", "payload1"));
        CHECK(sched.enqueue("nodeA", "sensor/temp", "payload2"));
        CHECK(!sched.enqueue("nodeB", "x", "orphan"));  // 未绑定对端 → 丢弃计数
        CHECK(sched.snapshot_stats().dropped_no_peer == 1);
        while (sched.drain_peer_one("nodeA")) {}
        CHECK(t.sent.size() == 2);
        CHECK(t.sent[0] == "payload1");
        CHECK(t.sent[1] == "payload2");
        sched.shutdown();
    }
}
