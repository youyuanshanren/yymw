// =============================================================================
// net_pubsub_demo — 跨节点 TCP 发布订阅（listen/connect 显式组网）
// 验证：两 Middleware 经 TCP 建连后数据有序送达、同机数据面走 UDS
// （Message::transport()=="ipc"）、
// NodeStats 计数（peers_connected / tcp_sent / tcp_recv）。
// 对应旧工程 video_pub / video_sub 的单机版；跨机部署见 comm_demo / big_frame_demo。
// =============================================================================
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

static constexpr std::uint16_t kPort = 17601;  // 固定端口，避免与其他 demo 冲突

int main()
{
    // ---- A：监听端（发布者）----
    yymw::Config ca = yymw::Config::createDefault();
    ca.node_name = "net-A";
    ca.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPort);
    ca.shm.mode = yymw::ShmMode::Disabled;  // 强制走网络面
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));

    // ---- B：连接端（订阅者）----
    yymw::Config cb = yymw::Config::createDefault();
    cb.node_name = "net-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    cb.shm.mode = yymw::ShmMode::Disabled;
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;
    std::vector<std::string> transports;
    auto sub = B->createSubscriber("net/data", [&](const yymw::Message& msg) {
        std::lock_guard<std::mutex> lk(m);
        got.emplace_back(static_cast<const char*>(msg.data()), msg.size());
        transports.push_back(msg.transport());
        cv.notify_all();
    });
    CHECK(sub != nullptr);
    auto pub = A->createPublisher("net/data");
    CHECK(pub != nullptr);

    // 等待建连完成（peers_connected 就绪即 HELLO 已交换、订阅重放已执行）；
    // 否则先发的消息会因"订阅通告未到达发布端"而丢失（DESIGN §13.3 正常语义）。
    bool connected = false;
    for (int i = 0; i < 200; ++i) {
        if (A->stats().peers_connected >= 1) {
            connected = true;
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    CHECK(connected);
    std::this_thread::sleep_for(100ms);  // SUB 重放余量

    // 40 条有序送达（TCP 可靠通道：不丢不重不乱序）
    constexpr int N = 40;
    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish("net-" + std::to_string(i)));
    }
    {
        std::unique_lock<std::mutex> lk(m);
        CHECK(cv.wait_for(lk, 5s, [&] { return got.size() >= static_cast<std::size_t>(N); }));
        CHECK(got.size() == static_cast<std::size_t>(N));       // 无重复
        for (int i = 0; i < N; ++i) {
            CHECK(got[static_cast<std::size_t>(i)] == "net-" + std::to_string(i));  // 有序
            CHECK(transports[static_cast<std::size_t>(i)] == "ipc");
        }
    }

    // 统计可见性
    CHECK(A->flush(1000));
    auto sa = A->stats();
    auto sb = B->stats();
    CHECK(sa.peers_connected >= 1);
    // 同机数据面优先走 UDS：数据帧计入 ipc_sent/ipc_recv，TCP 仅承载控面
    // （HELLO / SUB / ACK），故不再用 tcp_sent / tcp_recv 断言数据送达。
    CHECK(sa.ipc_sent >= static_cast<std::uint64_t>(N));
    CHECK(sb.ipc_recv >= static_cast<std::uint64_t>(N));
    std::printf("stats: A ipc_sent=%llu tcp_sent=%llu peers=%llu | B ipc_recv=%llu tcp_recv=%llu\n",
                (unsigned long long)sa.ipc_sent, (unsigned long long)sa.tcp_sent,
                (unsigned long long)sa.peers_connected, (unsigned long long)sb.ipc_recv,
                (unsigned long long)sb.tcp_recv);

    sub->shutdown();
    pub->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("net_pubsub_demo: PASS\n");
    return 0;
}
