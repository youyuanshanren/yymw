// =============================================================================
// fanout_demo — 视频帧多发场景（DESIGN §5.4 / G9）：一个节点发布视频帧，
//   同系统订阅者走共享内存零拷贝，局域网另一台设备走网络拷贝，发布者无感知。
//
// 三角色（对应真实部署）：
//   fanout_demo pub    <listen>       视频帧发布节点（监听；SHM 开）
//   fanout_demo local  <connect>      同机订阅节点（SHM 开 → transport=="shm"）
//   fanout_demo remote <connect>      局域网订阅节点（host_id 显式不同 +
//                                     SHM 关 → transport=="tcp" 网络拷贝）
//
// 每个订阅节点逐帧校验内容后回 ACK（"ack-local-N"/"ack-remote-N"），
// 发布端收齐两类 ACK 后打印 SUMMARY（PASS/FAIL）。
//
// 真机部署示例（板 = 视频源，PC = 局域网订阅）：
//   板上: ./fanout_demo pub tcp/0.0.0.0:7560
//         ./fanout_demo local tcp/127.0.0.1:7560
//   PC  : ./fanout_demo remote tcp/<板IP>:7560
// =============================================================================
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

static constexpr std::size_t kFrame = 1ull << 20;  // 1MB 视频帧
static constexpr int kFrames = 3;

static std::string make_frame(std::size_t n, std::uint8_t seq)
{
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(seq ^ (i & 0xFF));
    }
    return s;
}

// 发布端 SHM 池配置（slot 容纳 1MB 帧）
static void setup_pub_shm(yymw::Config& c)
{
    c.shm.mode = yymw::ShmMode::External;
    c.shm.alloc_mode = yymw::ShmAllocMode::Pooled;
    c.shm.threshold = 4096;
    c.shm.pool_slot_size = kFrame;
    c.shm.pool_slot_count = 4;
    c.shm.pool_wait_ms = 2000;
    c.shm.pool_retire_grace_ms = 150;
    c.shm.name_prefix = "yymw-fanout-demo";
}

// 订阅端通用：校验 + ACK；返回收到的 transport 序列
static int run_subscriber(yymw::Middleware& mw, const std::string& ack_tag,
                          std::vector<std::string>& transports)
{
    static std::mutex transports_m;  // 单订阅者回调保序，仅串行化容器访问
    auto ackpub = mw.create_publisher("fan/ack");
    CHECK(ackpub != nullptr);
    std::atomic<int> got{0};
    std::atomic<bool> all_ok{true};
    auto sub = mw.create_subscriber("cam/yuv", [&](const yymw::Message& m) {
        int idx = got.load();
        std::string want = make_frame(m.size(), static_cast<std::uint8_t>(idx));
        bool ok = m.size() == kFrame && std::memcmp(m.data(), want.data(), kFrame) == 0;
        {
            std::lock_guard<std::mutex> lk(transports_m);
            transports.push_back(m.transport());
        }
        std::printf("[%s] frame %d size=%zu via=%s match=%s\n", ack_tag.c_str(), idx, m.size(),
                    m.transport().c_str(), ok ? "OK" : "MISMATCH");
        if (!ok) {
            all_ok.store(false);
        } else {
            got.fetch_add(1);
        }
    });
    CHECK(sub != nullptr);
    std::this_thread::sleep_for(300ms);
    CHECK(ackpub->publish("ready-" + ack_tag));

    const auto t_end = std::chrono::steady_clock::now() + 30s;
    int acked = 0;
    while (std::chrono::steady_clock::now() < t_end) {
        int g = got.load();
        if (g > acked) {
            for (int k = acked; k < g; ++k) {
                ackpub->publish("ack-" + ack_tag + "-" + std::to_string(k + 1));
            }
            acked = g;
        }
        if (got.load() >= kFrames) {
            break;
        }
        std::this_thread::sleep_for(100ms);
    }
    CHECK(mw.flush(1000));
    int g = got.load();
    std::printf("[%s] SUMMARY got=%d/%d %s\n", ack_tag.c_str(), g, kFrames,
                (g == kFrames && all_ok.load()) ? "PASS" : "FAIL");
    sub->shutdown();
    ackpub->shutdown();
    return (g == kFrames && all_ok.load()) ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::printf("usage: %s pub <listen> | local <connect> | remote <connect>\n", argv[0]);
        return 2;
    }
    const std::string role = argv[1];
    const std::string ep = argv[2];

    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "fan-" + role;
    if (role == "pub") {
        cfg.listen_endpoint = ep;
        setup_pub_shm(cfg);
    } else if (role == "local") {
        cfg.connect_endpoint = ep;
        setup_pub_shm(cfg);  // 同机：SHM 能力开启 → 发布端按同机选路
    } else if (role == "remote") {
        cfg.connect_endpoint = ep;
        cfg.shm.mode = yymw::ShmMode::Disabled;
        cfg.discovery.host_id = "remote-device";  // 异机模拟/声明 → 走网络拷贝
    } else {
        std::printf("unknown role: %s\n", role.c_str());
        return 2;
    }
    auto mw = std::make_unique<yymw::Middleware>();
    CHECK(mw->initialize(cfg));

    if (role == "pub") {
        std::atomic<int> ack_local{0}, ack_remote{0};
        std::atomic<bool> ready_l{false}, ready_r{false};
        auto acksub = mw->create_subscriber("fan/ack", [&](const yymw::Message& m) {
            std::string s(static_cast<const char*>(m.data()), m.size());
            if (s.rfind("ready-local", 0) == 0) {
                ready_l.store(true);
            } else if (s.rfind("ready-remote", 0) == 0) {
                ready_r.store(true);
            } else if (s.rfind("ack-local-", 0) == 0) {
                ack_local.fetch_add(1);
            } else if (s.rfind("ack-remote-", 0) == 0) {
                ack_remote.fetch_add(1);
            }
        });
        CHECK(acksub != nullptr);
        auto datapub = mw->create_publisher("cam/yuv");
        CHECK(datapub != nullptr);

        // 握手：等两类订阅端 ready（SUB 传播完成）再发布（DESIGN §13.3）
        for (int i = 0; i < 600 && !(ready_l.load() && ready_r.load()); ++i) {
            std::this_thread::sleep_for(50ms);
        }
        CHECK(ready_l.load() && ready_r.load());
        std::printf("[pub] both subscribers ready, publishing %d frames of %zu KB\n", kFrames,
                    kFrame >> 10);

        for (int i = 0; i < kFrames; ++i) {
            auto buf = datapub->borrow(kFrame);
            CHECK(buf.valid() && buf.is_shm());
            std::string want = make_frame(kFrame, static_cast<std::uint8_t>(i));
            std::memcpy(buf.data(), want.data(), kFrame);
            CHECK(datapub->publish(std::move(buf)));
            std::printf("[pub] sent frame %d (zero-copy borrow)\n", i);
            std::this_thread::sleep_for(300ms);
        }
        CHECK(mw->flush(5000));
        for (int i = 0; i < 200 && (ack_local.load() < kFrames || ack_remote.load() < kFrames);
             ++i) {
            std::this_thread::sleep_for(50ms);
        }
        int al = ack_local.load(), ar = ack_remote.load();
        std::printf("[pub] SUMMARY ack_local=%d/%d ack_remote=%d/%d %s\n", al, kFrames, ar,
                    kFrames, (al == kFrames && ar == kFrames) ? "PASS" : "FAIL");
        acksub->shutdown();
        datapub->shutdown();
        mw->shutdown();
        return (al == kFrames && ar == kFrames) ? 0 : 1;
    }

    // local / remote 订阅角色
    std::vector<std::string> transports;
    int rc = run_subscriber(*mw, role, transports);
    bool shm_path = (role == "local");
    for (auto& t : transports) {
        if (shm_path && t != "shm") {
            std::printf("[local] ERROR: expected shm transport, got %s\n", t.c_str());
            rc = 1;
        }
        if (!shm_path && t != "tcp") {
            std::printf("[remote] ERROR: expected tcp transport, got %s\n", t.c_str());
            rc = 1;
        }
    }
    mw->shutdown();
    return rc;
}
