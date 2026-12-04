// 多发选路 e2e（DESIGN §5.4 / G9）：同一 topic 的视频帧发布，
//   同机订阅者 → SHM 描述符零拷贝（transport=="shm"）；
//   异机订阅者（host_id 不同，模拟局域网另一台设备）→ 字节拷贝网络帧
//   （transport=="tcp"，fallback_copy=true 默认开）。
//   发布者 borrow() 零拷贝一次，Router 按订阅者逐个选路，无感知。
// 异机模拟：显式指定 discovery.host_id 不同的值（选路依据即 host_id）。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/shm_buffer.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

static constexpr std::uint16_t kPort = 17620;
static constexpr std::size_t kFrame = 1ull << 20;  // 1MB 视频帧

static std::string make_frame(std::size_t n, std::uint8_t seq)
{
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(seq ^ (i & 0xFF));
    }
    return s;
}

struct Collector
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;
    std::vector<std::string> transports;
    void operator()(const yymw::Message& msg)
    {
        std::lock_guard<std::mutex> lk(m);
        got.emplace_back(static_cast<const char*>(msg.data()), msg.size());
        transports.push_back(msg.transport());
        cv.notify_all();
    }
    bool wait_for(std::size_t n, int ms)
    {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(ms),
                           [&] { return got.size() >= n; });
    }
};

int main()
{
    // ---- P：发布者（同机 SHM 数据面开启）----
    yymw::Config cp = yymw::Config::create_default();
    cp.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cp.node_name = "fan-P";
    cp.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPort);
    cp.shm.mode = yymw::ShmMode::External;
    cp.shm.alloc_mode = yymw::ShmAllocMode::Pooled;
    cp.shm.threshold = 4096;
    cp.shm.pool_slot_size = kFrame;
    cp.shm.pool_slot_count = 4;
    cp.shm.pool_wait_ms = 2000;
    cp.shm.pool_retire_grace_ms = 150;
    cp.shm.name_prefix = "yymw-fanout";
    auto beP = std::make_unique<yymw::CoreBackend>(cp);
    yymw::CoreBackend* rp = beP.get();
    auto P = std::make_unique<yymw::Middleware>(std::move(beP));
    CHECK(P->initialize(cp));
    CHECK(rp->effective_shm_mode() == yymw::ShmMode::External);

    // ---- L：同机订阅者（host_id 相同、SHM 能力开启 → 应走 SHM 描述符）----
    yymw::Config cl = cp;
    cl.node_name = "fan-L";
    cl.listen_endpoint.clear();
    cl.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    auto L = std::make_unique<yymw::Middleware>();
    CHECK(L->initialize(cl));

    // ---- R：异机模拟（host_id 显式不同、SHM 关 → 应走网络拷贝）----
    yymw::Config cr = yymw::Config::create_default();
    cr.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cr.node_name = "fan-R";
    cr.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    cr.shm.mode = yymw::ShmMode::Disabled;
    cr.discovery.host_id = "other-device";  // 与本机不同 → 发布端按异机选路
    auto R = std::make_unique<yymw::Middleware>();
    CHECK(R->initialize(cr));

    Collector colL, colR;
    auto subL = L->create_subscriber("cam/yuv", [&](const yymw::Message& m) { colL(m); });
    auto subR = R->create_subscriber("cam/yuv", [&](const yymw::Message& m) { colR(m); });
    CHECK(subL != nullptr && subR != nullptr);
    auto pub = P->create_publisher("cam/yuv");
    CHECK(pub != nullptr);

    // 等两个订阅者的 SUB 都传播到发布端
    bool both = false;
    for (int i = 0; i < 300 && !both; ++i) {
        both = rp->has_remote_subscriber("cam/yuv");
        std::this_thread::sleep_for(10ms);
    }
    // has_remote_subscriber 只要有任一远端命中即 true；再等 200ms 让第二个 SUB 到达
    CHECK(both);
    std::this_thread::sleep_for(200ms);

    // ---- 发布 10 帧 1MB：条数 > slot 数(4)，验证 slot 复用 + 双路同发 ----
    constexpr int N = 10;
    for (int i = 0; i < N; ++i) {
        auto buf = pub->borrow(kFrame);
        CHECK(buf.valid() && buf.is_shm());
        std::string want = make_frame(kFrame, static_cast<std::uint8_t>(i));
        std::memcpy(buf.data(), want.data(), kFrame);
        CHECK(pub->publish(std::move(buf)));
        std::this_thread::sleep_for(120ms);  // 留出 attach/释放/复用窗口
    }
    CHECK(L->flush(3000));
    CHECK(R->flush(3000));

    // 同机订阅者：全部经 SHM 零拷贝到达
    CHECK(colL.wait_for(N, 8000));
    CHECK(colL.got.size() == static_cast<std::size_t>(N));
    for (int i = 0; i < N; ++i) {
        CHECK(colL.transports[static_cast<std::size_t>(i)] == "shm");
        CHECK(colL.got[static_cast<std::size_t>(i)] == make_frame(kFrame, static_cast<std::uint8_t>(i)));
    }

    // 异机订阅者：全部经 TCP 网络拷贝到达（fallback_copy）
    CHECK(colR.wait_for(N, 8000));
    CHECK(colR.got.size() == static_cast<std::size_t>(N));
    for (int i = 0; i < N; ++i) {
        CHECK(colR.transports[static_cast<std::size_t>(i)] == "tcp");
        CHECK(colR.got[static_cast<std::size_t>(i)] == make_frame(kFrame, static_cast<std::uint8_t>(i)));
    }

    // 指标：发布端 shm_published、同机订阅端 shm_received 覆盖；异机端走 tcp。
    // SHM 独占原则由 transports 全为 "shm" 证明（tcp_recv 含 HELLO/SUB 控制帧，不做 0 断言）。
    auto sp = P->stats();
    CHECK(sp.shm_published >= static_cast<std::uint64_t>(N));
    auto sl = L->stats();
    CHECK(sl.shm_received >= static_cast<std::uint64_t>(N));
    auto sr = R->stats();
    CHECK(sr.tcp_recv >= static_cast<std::uint64_t>(N));
    CHECK(sr.shm_received == 0);
    std::printf("fanout: L(shm)=%zu frames, R(tcp)=%zu frames, no cross-duplication\n",
                colL.got.size(), colR.got.size());

    subL->shutdown();
    subR->shutdown();
    pub->shutdown();
    L->shutdown();
    R->shutdown();
    P->shutdown();
    std::printf("test_pubsub_fanout: OK\n");
    return 0;
}
