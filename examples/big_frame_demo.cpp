// =============================================================================
// big_frame_demo — 跨机 4MB 大帧可靠传输（配对 demo，参照旧工程 chunked_pub/sub）。
//   sub 端：连接后先通告 "ready"（SUB 传播握手），再逐帧校验并 ACK；
//   pub 端：收到 "ready" 后发布 5 帧 4MB（内容模式化），等待逐帧 ACK。
// 重要语义（DESIGN §13.3）：发布早于订阅通告到达会被丢弃（不缓存历史），
// 因此用 "ready" 握手保证发布开始时订阅已生效。
// 用法（两台主机各跑一端）：
//   big_frame_demo pub tcp/0.0.0.0:7557      # 监听端（发布）
//   big_frame_demo sub tcp/<对端IP>:7557     # 连接端（校验+ACK）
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

static std::string make_payload(std::size_t n, std::uint8_t seed)
{
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(seed + (i & 0xFF) ^ (i >> 8));
    }
    return s;
}

static std::atomic<int> acks{0};
static std::atomic<bool> ready{false};
static std::atomic<int> got{0};
static std::atomic<bool> all_ok{true};

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::printf("usage: %s pub <listen> | sub <connect>\n", argv[0]);
        return 2;
    }
    const std::string role = argv[1];
    const std::string ep = argv[2];
    constexpr std::size_t kBig = 4ull << 20;
    constexpr int kFrames = 5;

    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "big-" + role;
    cfg.shm.mode = yymw::ShmMode::Disabled;
    cfg.registry.enabled = false;
    cfg.discovery.enabled = false;
    if (role == "pub") {
        cfg.listen_endpoint = ep;
    } else {
        cfg.connect_endpoint = ep;
    }
    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));

    auto pub = mw->create_publisher("big/ack");
    CHECK(pub != nullptr);

    if (role == "pub") {
        auto acksub = mw->create_subscriber("big/ack", [&](const yymw::Message& m) {
            std::string s(static_cast<const char*>(m.data()), m.size());
            if (s == "ready") {
                ready.store(true);
                return;
            }
            std::printf("[pub] ACK: %s\n", s.c_str());
            acks.fetch_add(1);
        });
        CHECK(acksub != nullptr);
        auto datapub = mw->create_publisher("big/frame");
        CHECK(datapub != nullptr);

        // 握手：等订阅端 "ready"（SUB 通告已传播到本节点）再发布
        for (int i = 0; i < 300 && !ready.load(); ++i) {
            std::this_thread::sleep_for(50ms);
        }
        CHECK(ready.load());

        for (int i = 0; i < kFrames; ++i) {
            std::string body = make_payload(kBig, static_cast<std::uint8_t>(i * 37 + 1));
            CHECK(datapub->publish(body));
            std::printf("[pub] sent 4MB frame %d\n", i);
            std::this_thread::sleep_for(200ms);
        }
        CHECK(mw->flush(5000));
        for (int i = 0; i < 200 && acks.load() < kFrames; ++i) {
            std::this_thread::sleep_for(50ms);
        }
        int a = acks.load();
        std::printf("[pub] SUMMARY acks=%d/%d %s\n", a, kFrames,
                    a == kFrames ? "PASS" : "FAIL");
        acksub->shutdown();
        datapub->shutdown();
        pub->shutdown();
        mw->shutdown();
        return a == kFrames ? 0 : 1;
    }

    // ---- sub 端：校验 + ACK ----
    auto sub = mw->create_subscriber("big/frame", [&](const yymw::Message& m) {
        int idx = got.load();
        std::string want = make_payload(m.size(), static_cast<std::uint8_t>(idx * 37 + 1));
        bool ok = m.size() == kBig && std::memcmp(m.data(), want.data(), kBig) == 0;
        if (ok) {
            got.fetch_add(1);
        } else {
            all_ok.store(false);
        }
        std::printf("[sub] got frame %d size=%zu match=%s\n", idx, m.size(),
                    ok ? "OK" : "MISMATCH");
    });
    CHECK(sub != nullptr);
    std::this_thread::sleep_for(300ms);  // 订阅注册
    CHECK(pub->publish("ready"));        // 握手通告（SUB 传播完成后 pub 才开发）

    const auto t_end = std::chrono::steady_clock::now() + 25s;
    int acked = 0;
    while (std::chrono::steady_clock::now() < t_end) {
        int g = got.load();
        if (g > acked) {
            for (int k = acked; k < g; ++k) {
                pub->publish("acked-" + std::to_string(k + 1));
            }
            acked = g;
        }
        if (got.load() >= kFrames) {
            break;
        }
        std::this_thread::sleep_for(100ms);
    }
    CHECK(mw->flush(1000));
    int g = got.load();
    std::printf("[sub] SUMMARY got=%d/%d %s\n", g, kFrames,
                (g == kFrames && all_ok.load()) ? "PASS" : "FAIL");
    sub->shutdown();
    pub->shutdown();
    mw->shutdown();
    return (g == kFrames && all_ok.load()) ? 0 : 1;
}
