// =============================================================================
// reconnect_demo —— 零配置跨机 pub/sub 自动建连 + 掉线重启自动重连验证。
//
// 两台机器各跑一个实例，不配置 connect_endpoint（零 IP 直连），只配置：
//   - 本机 beacon 单播端口（mcast_group="0.0.0.0" → 单播 socket，规避组播依赖）
//   - 对端 beacon IP:port（unicast_peers，仅用于交换通告，不是数据连接目标）
// 双方通过 beacon v2 内联主题（pub=<tag>/data、sub=<peer_tag>/#）无状态匹配 →
// 自动按 key 建连 → 双向 pub/sub。杀掉一端进程（kill -9）后重启 → 新 uuid
// 首拍通告 → 对端自动重建连接 → 数据恢复。
//
// 用法：
//   reconnect_demo <self_tag> <peer_tag> <local_beacon_port> <peer_beacon_ip:port> <seconds>
// 例：
//   PC:      reconnect_demo pc dev 47001 192.168.42.129:47002 60
//   Android: reconnect_demo dev pc 47002 192.168.42.1:47001 60
//
// 每秒打印 STATS（recv_local/recv_peer/up/down/connected），结尾 SUMMARY 并以
// 0（收到过对端数据）/1（未达标）退出，便于脚本断言。
// =============================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

int main(int argc, char** argv)
{
    if (argc < 6) {
        std::fprintf(stderr, "usage: %s <self_tag> <peer_tag> <local_beacon_port> "
                             "<peer_beacon_ip:port> <seconds>\n", argv[0]);
        return 2;
    }
    const std::string self = argv[1];
    const std::string peer = argv[2];
    const int beacon_port = std::atoi(argv[3]);
    const std::string peer_beacon = argv[4];
    const int seconds = std::atoi(argv[5]);

    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "rc-" + self;
    cfg.listen_endpoint = "tcp/0.0.0.0:0";  // 临时 TCP 控制面（beacon 通告 ctrl_port）
    cfg.shm.mode = yymw::ShmMode::Disabled;
    cfg.registry.enabled = false;           // 跨机验证不依赖同机注册表
    cfg.registry.auto_connect = false;
    cfg.net.ipc_mode = "tcp";               // 跨机无 UDS
    cfg.discovery.enabled = true;
    cfg.discovery.mcast_group = "0.0.0.0";  // 非组播 → 单播 socket
    cfg.discovery.mcast_port = static_cast<std::uint16_t>(beacon_port);
    cfg.discovery.beacon_ms = 200;
    cfg.discovery.lease_ms = 2000;
    cfg.discovery.unicast_peers = {peer_beacon};

    auto mw = std::make_unique<yymw::Middleware>();
    if (!mw->initialize(cfg)) {
        std::fprintf(stderr, "[%s] initialize failed\n", self.c_str());
        return 3;
    }

    std::atomic<long> recv_peer{0};
    std::atomic<long> recv_total{0};
    std::atomic<long> ups{0};
    std::atomic<long> downs{0};
    if (!mw->enable_discovery(
            "tag=" + self,
            [&](const yymw::PeerInfo&) { ups.fetch_add(1); },
            [&](const yymw::PeerInfo&) { downs.fetch_add(1); })) {
        std::fprintf(stderr, "[%s] enable_discovery failed\n", self.c_str());
        return 4;
    }

    const std::string pub_topic = self + "/data";
    const std::string peer_topic = peer + "/data";
    auto sub = mw->create_subscriber(peer + "/#", [&](const yymw::Message& m) {
        recv_total.fetch_add(1);
        if (m.topic() == peer_topic) {
            long n = recv_peer.fetch_add(1) + 1;
            if (n <= 3 || n % 20 == 0) {
                std::printf("[%s] RECV #%ld topic=%s bytes=%zu\n", self.c_str(), n,
                            m.topic().c_str(), m.size());
                std::fflush(stdout);
            }
        }
    });
    auto pub = mw->create_publisher(pub_topic);
    if (!sub || !pub) {
        std::fprintf(stderr, "[%s] create pub/sub failed\n", self.c_str());
        return 5;
    }

    std::printf("[%s] START self=%s peer=%s beacon=%d peer_beacon=%s\n", self.c_str(),
                self.c_str(), peer.c_str(), beacon_port, peer_beacon.c_str());
    std::fflush(stdout);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    long seq = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const std::string payload = self + "-" + std::to_string(++seq);
        pub->publish(payload.data(), payload.size());
        const auto st = mw->stats();
        std::printf("[%s] STATS recv_peer=%ld recv_total=%ld up=%ld down=%ld peers=%llu\n",
                    self.c_str(), recv_peer.load(), recv_total.load(), ups.load(), downs.load(),
                    static_cast<unsigned long long>(st.peers_connected));
        std::fflush(stdout);
        std::this_thread::sleep_for(1s);
    }

    const long got = recv_peer.load();
    std::printf("[%s] SUMMARY recv_peer=%ld up=%ld down=%ld %s\n", self.c_str(), got, ups.load(),
                downs.load(), got > 0 ? "PASS" : "FAIL");
    std::fflush(stdout);
    return got > 0 ? 0 : 1;
}
