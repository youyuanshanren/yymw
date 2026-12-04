// =============================================================================
// shm_demo — ShmBuffer 零拷贝发布 / 订阅（DESIGN §7）
//   External 模式：borrow() ≥threshold 借出共享内存 slot → 写入 →
//   publish(ShmBuffer&&) 零拷贝发布；订阅端 Message 持有段引用（引用计数
//   随 Message 生命周期），transport=="shm"。
//   Linux：POSIX shm 按名 attach；Android：memfd + FdChannel 传 fd
//   （与旧 yymw 安卓已验证路径一致）。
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

static constexpr std::uint16_t kPort = 17602;

int main()
{
    const bool kExpectShm = true;  // Linux/Android 均支持 External 零拷贝

    auto setup = [](yymw::Config& c, const char* name) {
        c.node_name = name;
        c.shm.mode = yymw::ShmMode::External;
        c.shm.alloc_mode = yymw::ShmAllocMode::Pooled;
        c.shm.threshold = 4096;
        c.shm.pool_slot_size = 8ull << 20;  // 容纳 4MB 大帧
        c.shm.pool_slot_count = 4;
        c.shm.pool_wait_ms = 2000;
        c.shm.pool_retire_grace_ms = 150;
        c.shm.name_prefix = "yymw-shm-demo";
    };

    // A：监听端（发布者）
    yymw::Config ca = yymw::Config::create_default();
    setup(ca, "shm-A");
    ca.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPort);
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));
    CHECK(A->effective_shm_mode() ==
          (kExpectShm ? yymw::ShmMode::External : yymw::ShmMode::Disabled));

    // B：连接端（订阅者）
    yymw::Config cb = yymw::Config::create_default();
    setup(cb, "shm-B");
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    std::atomic<int> recv{0};
    std::atomic<int> shm_recv{0};
    std::string got_big;
    bool big_ok = false;
    std::atomic<bool> big_done{false};
    auto sub = B->create_subscriber("shm/topic", [&](const yymw::Message& m) {
        recv.fetch_add(1);
        if (m.is_shm()) {
            shm_recv.fetch_add(1);
        }
        if (m.size() >= (4ull << 20)) {  // 4MB 大帧内容校验
            auto* p = static_cast<const std::uint8_t*>(m.data());
            bool match = true;
            for (std::size_t i = 0; i < m.size(); i += 4096) {
                if (p[i] != static_cast<std::uint8_t>(i & 0xFF)) {
                    match = false;
                    break;
                }
            }
            big_ok = match;
            big_done.store(true);
            got_big = "size=" + std::to_string(m.size());
        }
    });
    CHECK(sub != nullptr);
    auto pub = A->create_publisher("shm/topic");
    CHECK(pub != nullptr);

    // 等待建连 + 订阅通告传播（否则先发消息会被丢弃，DESIGN §13.3）
    bool connected = false;
    for (int i = 0; i < 200; ++i) {
        if (A->stats().peers_connected >= 1) {
            connected = true;
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    CHECK(connected);
    std::this_thread::sleep_for(100ms);

    // ---- 借出→写入→零拷贝发布：条数 > slot 数，证明引用归零后 slot 复用 ----
    for (int i = 0; i < 8; ++i) {
        std::string body(8192 + static_cast<std::size_t>(i) * 16, '\0');
        for (std::size_t k = 0; k < body.size(); ++k) {
            body[k] = static_cast<char>(i & 0xFF);
        }
        auto buf = pub->borrow(body.size());
        CHECK(buf.valid());
        CHECK(buf.is_shm() == kExpectShm);
        std::memcpy(buf.data(), body.data(), body.size());
        CHECK(pub->publish(std::move(buf)));
        std::this_thread::sleep_for(80ms);
    }

    // ---- 4MB 大帧 ----
    {
        const std::size_t big_n = 4ull << 20;
        auto buf = pub->borrow(big_n);
        CHECK(buf.valid());
        auto* p = static_cast<std::uint8_t*>(buf.data());
        for (std::size_t i = 0; i < big_n; i += 1) {
            p[i] = static_cast<std::uint8_t>(i & 0xFF);
        }
        CHECK(pub->publish(std::move(buf)));
    }

    CHECK(B->flush(3000));
    for (int i = 0; i < 300 && !big_done.load(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(recv.load() >= 9);
    CHECK(big_done.load() && big_ok);  // 4MB 内容一致
    if (kExpectShm) {
        CHECK(shm_recv.load() >= 9);   // 全部走零拷贝描述符路径
        auto sa = A->stats();
        auto sb = B->stats();
        CHECK(sa.shm_published >= 9);
        CHECK(sb.shm_received >= 9);
    }
    std::printf("shm mode=%s big_frame %s shm_msgs=%d\n",
                kExpectShm ? "external(zero-copy)" : "disabled",
                got_big.c_str(), shm_recv.load());

    sub->shutdown();
    pub->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("shm_demo: PASS\n");
    return 0;
}
