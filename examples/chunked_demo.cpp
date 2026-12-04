// =============================================================================
// chunked_demo — 大帧自动拆包 / 组包（DESIGN §5.6）：拷贝消息超过
// chunked.threshold 时发布端自动切块，订阅端按 frame_id 重组，业务透明。
// 验证：100KB 消息跨节点内容一致 + 双端 chunked 统计（帧数 / 块数）。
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

static constexpr std::uint16_t kPort = 17605;

static std::string make_payload(std::size_t n, std::uint8_t seed)
{
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(seed + (i & 0xFF));
    }
    return s;
}

int main()
{
    yymw::Config ca = yymw::Config::create_default();
    ca.node_name = "chunk-A";
    ca.listen_endpoint = "tcp/0.0.0.0:" + std::to_string(kPort);
    ca.shm.mode = yymw::ShmMode::Disabled;
    ca.chunked.enabled = true;
    ca.chunked.threshold = 1024;  // 故意调低：小消息也走分块路径
    ca.chunked.chunk_size = 800;
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));

    yymw::Config cb = ca;
    cb.node_name = "chunk-B";
    cb.listen_endpoint.clear();
    cb.connect_endpoint = "tcp/127.0.0.1:" + std::to_string(kPort);
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    constexpr int N = 5;
    constexpr std::size_t kSize = 100u << 10;  // 100KB → 约 128 块/帧
    std::atomic<int> recv{0};
    std::atomic<bool> all_ok{true};
    auto sub = B->create_subscriber("chunk/topic", [&](const yymw::Message& m) {
        int idx = recv.fetch_add(1);
        std::string want = make_payload(kSize, static_cast<std::uint8_t>(idx));
        if (m.size() != kSize ||
            std::memcmp(m.data(), want.data(), kSize) != 0) {
            all_ok.store(false);
        }
    });
    CHECK(sub != nullptr);
    auto pub = A->create_publisher("chunk/topic");
    CHECK(pub != nullptr);
    std::this_thread::sleep_for(500ms);

    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish(make_payload(kSize, static_cast<std::uint8_t>(i))));
    }
    for (int i = 0; i < 500 && recv.load() < N; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(recv.load() == N);      // 收齐 5 帧
    CHECK(all_ok.load());         // 内容逐字节一致（重组正确）

    // 双端 chunked 统计：发布端分块、订阅端重组
    CHECK(pub->chunked_frames_published() == static_cast<std::uint64_t>(N));
    CHECK(pub->chunked_chunks_published() >= static_cast<std::uint64_t>(N) * 100);
    CHECK(pub->chunked_failures() == 0);
    CHECK(sub->chunked_frames() == static_cast<std::uint64_t>(N));
    CHECK(sub->chunked_chunks() >= static_cast<std::uint64_t>(N) * 100);
    CHECK(sub->chunked_dropped_frames() == 0);
    CHECK(sub->chunked_malformed_chunks() == 0);
    std::printf("chunked: %llu frames, %llu chunks (per-frame ~%llu), reassembled OK\n",
                (unsigned long long)pub->chunked_frames_published(),
                (unsigned long long)pub->chunked_chunks_published(),
                (unsigned long long)(pub->chunked_chunks_published() / N));

    sub->shutdown();
    pub->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("chunked_demo: PASS\n");
    return 0;
}
