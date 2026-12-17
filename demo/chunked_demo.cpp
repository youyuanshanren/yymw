// =============================================================================
// chunked_demo — 大帧自动拆包 / 组包（DESIGN §5.6）：拷贝消息超过
// chunked.threshold 时发布端自动切块，订阅端按 frame_id 重组，业务透明。
// 验证：100KB 消息跨节点内容一致 + 双端 chunked 统计（帧数 / 块数）。
// 零配置自动发现：无需 IP / 端口，registry.auto_connect=true（默认）。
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

static std::string makePayload(std::size_t n, std::uint8_t seed)
{
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(seed + (i & 0xFF));
    }
    return s;
}

int main()
{
    yymw::Config ca = yymw::Config::createDefault();
    ca.node_name = "chunk-A";
    ca.registry.segment_name = "yymw-chunked-demo";
    ca.shm.mode = yymw::ShmMode::Disabled;
    ca.chunked.enabled = true;
    ca.chunked.threshold = 1024;  // 故意调低：小消息也走分块路径
    ca.chunked.chunk_size = 800;
    auto A = std::make_unique<yymw::Middleware>();
    CHECK(A->initialize(ca));

    yymw::Config cb = ca;
    cb.node_name = "chunk-B";
    cb.registry.segment_name = "yymw-chunked-demo";
    auto B = std::make_unique<yymw::Middleware>();
    CHECK(B->initialize(cb));

    constexpr int N = 5;
    constexpr std::size_t kSize = 100u << 10;  // 100KB → 约 128 块/帧
    std::atomic<int> recv{0};
    std::atomic<bool> all_ok{true};
    auto sub = B->createSubscriber("chunk/topic", [&](const yymw::Message& m) {
        int idx = recv.fetch_add(1);
        std::string want = makePayload(kSize, static_cast<std::uint8_t>(idx));
        if (m.size() != kSize ||
            std::memcmp(m.data(), want.data(), kSize) != 0) {
            all_ok.store(false);
        }
    });
    CHECK(sub != nullptr);
    auto pub = A->createPublisher("chunk/topic");
    CHECK(pub != nullptr);

    // 等待零配置自动发现建连 + 订阅通告传播
    bool connected = false;
    for (int i = 0; i < 200 && !connected; ++i) {
        connected = A->stats().peers_connected >= 1;
        std::this_thread::sleep_for(10ms);
    }
    CHECK(connected);
    std::this_thread::sleep_for(200ms);  // SUB 重放余量

    for (int i = 0; i < N; ++i) {
        CHECK(pub->publish(makePayload(kSize, static_cast<std::uint8_t>(i))));
    }
    for (int i = 0; i < 500 && recv.load() < N; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(recv.load() == N);      // 收齐 5 帧
    CHECK(all_ok.load());         // 内容逐字节一致（重组正确）

    // 双端 chunked 统计：发布端分块、订阅端重组
    CHECK(pub->chunkedFramesPublished() == static_cast<std::uint64_t>(N));
    CHECK(pub->chunkedChunksPublished() >= static_cast<std::uint64_t>(N) * 100);
    CHECK(pub->chunkedFailures() == 0);
    CHECK(sub->chunkedFrames() == static_cast<std::uint64_t>(N));
    CHECK(sub->chunkedChunks() >= static_cast<std::uint64_t>(N) * 100);
    CHECK(sub->chunkedDroppedFrames() == 0);
    CHECK(sub->chunkedMalformedChunks() == 0);
    std::printf("chunked: %llu frames, %llu chunks (per-frame ~%llu), reassembled OK\n",
                (unsigned long long)pub->chunkedFramesPublished(),
                (unsigned long long)pub->chunkedChunksPublished(),
                (unsigned long long)(pub->chunkedChunksPublished() / N));

    sub->shutdown();
    pub->shutdown();
    B->shutdown();
    A->shutdown();
    std::printf("chunked_demo: PASS\n");
    return 0;
}
