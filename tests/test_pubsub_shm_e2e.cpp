// M3 e2e：CoreBackend 级同机零拷贝数据面验证（DESIGN §7 / §13.6）。
//   两个 Middleware 同处本机（host_id 相同）经 TCP 建连交换 HELLO（含 kCapShm）
//   + SUB。发布者 borrow() 借出 ≥threshold 的共享内存 slot，写入载荷后
//   publish(ShmBuffer&&)：同机对端仅搬运描述符（SHM_DATA），订阅端按名 attach
//   得到 Segment 并投递（Message 持有引用，随其生命周期 release）。断言：
//     - 订阅者收齐且内容/顺序正确；
//     - 消息 transport 标注 "shm"（证明走零拷贝描述符路径，而非 TCP 拷贝回退）；
//     - 发布条数远大于 pool slot 数仍能全部 "shm" 送达 → slot 引用归零后可复用；
//     - ≥4MB 大帧零拷贝送达且内容正确；
//     - 发布者 stats().shm_published、订阅者 stats().shm_received 覆盖投递。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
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

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using namespace std::chrono_literals;

namespace {
struct Collector
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;
    std::vector<std::string> transports;

    void operator()(const yymw::Message& msg)
    {
        std::string s(static_cast<const char*>(msg.data()), msg.size());
        std::string tr = msg.transport();
        {
            std::lock_guard<std::mutex> lk(m);
            got.push_back(std::move(s));
            transports.push_back(std::move(tr));
        }
        cv.notify_all();
    }

    bool wait_for(std::size_t n, int timeout_ms)
    {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return got.size() >= n; });
    }
};

bool wait_until(const std::function<bool()>& pred, int timeout_ms)
{
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(timeout_ms)) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

std::string make_payload(std::size_t n, std::uint8_t seed)
{
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(static_cast<std::uint8_t>(seed + (i & 0xFF)));
    }
    return s;
}
}  // namespace

int main()
{
    constexpr std::size_t kSlotCount = 4;         // 小池：迫使 slot 引用归零后复用
    constexpr std::size_t kSlotSize = 8ull << 20;  // 8 MiB slot，容纳 4MB 大帧

    auto setup_shm = [&](yymw::Config& c) {
        c.shm.mode = yymw::ShmMode::External;
        c.shm.alloc_mode = yymw::ShmAllocMode::Pooled;
        c.shm.threshold = 4096;
        c.shm.pool_slot_size = kSlotSize;
        c.shm.pool_slot_count = kSlotCount;
        c.shm.pool_wait_ms = 3000;      // 池满时等待空闲 slot（迫使借用引用归零后的 slot）
        c.shm.pool_retire_grace_ms = 150;  // 发布者引用短窗回收
        c.shm.name_prefix = "yymw-m3-e2e";
    };

    // A：监听端（发布者）
    yymw::Config ca = yymw::Config::create_default();
    ca.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    ca.node_name = "shm-node-A";
    ca.listen_endpoint = "tcp/127.0.0.1:0";
    setup_shm(ca);
    auto beA = std::make_unique<yymw::CoreBackend>(ca);
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A(std::move(beA));
    CHECK(A.initialize(ca));
    CHECK(ra->effective_shm_mode() == yymw::ShmMode::External);  // SHM 平面已启用
    CHECK(ra->shm_provider() != nullptr);
    CHECK(wait_until([&] { return ra->listen_port() != 0; }, 2000));
    const std::uint16_t portA = ra->listen_port();
    CHECK(portA != 0);

    // B：连接端（订阅者）
    yymw::Config cb = yymw::Config::create_default();
    cb.registry.auto_connect = false;  // 并行用例隔离：关闭同机自动建连
    cb.node_name = "shm-node-B";
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(portA);
    setup_shm(cb);
    auto beB = std::make_unique<yymw::CoreBackend>(cb);
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B(std::move(beB));
    CHECK(B.initialize(cb));

    Collector col;
    auto sub = B.create_subscriber("shm/topic", [&col](const yymw::Message& m) { col(m); });
    CHECK(sub != nullptr);
    auto pub = A.create_publisher("shm/topic");
    CHECK(pub != nullptr);

    // 等待建连 + B 的订阅通告传播到 A（此时 HELLO 已交换，kCapShm 已登记）
    CHECK(wait_until([&] { return ra->has_remote_subscriber("shm/topic"); }, 3000));

    // 1) 多条零拷贝发布，条数远大于 slot 数 → 全部 "shm" 送达即证明引用归零可复用
    const int N = 12;
    std::vector<std::string> expected;
    for (int i = 0; i < N; ++i) {
        std::string body = make_payload(8192 + static_cast<std::size_t>(i) * 16,
                                        static_cast<std::uint8_t>(i));
        expected.push_back(body);
        auto buf = pub->borrow(body.size());
        CHECK(buf.is_shm());  // 达到阈值，应借出共享内存
        std::memcpy(buf.data(), body.data(), body.size());
        CHECK(pub->publish(std::move(buf)));
        // 稍作停顿：让订阅端 attach→投递→释放、发布者引用到期回收，slot 得以往回复用
        // （发布条数 N=12 远大于 slot 数 4，全部 "shm" 送达即证明引用归零与复用）。
        std::this_thread::sleep_for(120ms);
    }

    // 2) ≥4MB 大帧零拷贝
    {
        std::string big = make_payload(4ull << 20, 0xAB);
        expected.push_back(big);
        auto buf = pub->borrow(big.size());
        CHECK(buf.is_shm());
        std::memcpy(buf.data(), big.data(), big.size());
        CHECK(pub->publish(std::move(buf)));
    }

    CHECK(col.wait_for(expected.size(), 5000));
    {
        std::lock_guard<std::mutex> lk(col.m);
        CHECK(col.got.size() >= expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK(col.transports[i] == "shm");  // 零拷贝描述符路径
            CHECK(col.got[i] == expected[i]);   // 内容一致（含 4MB 大帧）
        }
    }

    // 3) 指标可见性
    yymw::NodeStats sa = ra->stats();
    CHECK(sa.peers_connected >= 1);
    CHECK(sa.shm_published >= static_cast<std::uint64_t>(expected.size()));
    yymw::NodeStats sb = rb->stats();
    CHECK(sb.shm_received >= static_cast<std::uint64_t>(expected.size()));

    sub->shutdown();
    pub->shutdown();
    B.shutdown();
    A.shutdown();

    std::printf("test_pubsub_shm_e2e: OK\n");
    return 0;
}
