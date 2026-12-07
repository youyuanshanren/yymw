// =============================================================================
// comm_demo —— 跨机通信验证示例（PC ↔ Android 开发板 / 任意两台主机）。
//
// 设计：两台机器各跑一个实例。一端 listen，另一端 connect，二者建立一条双向
// TCP 控面连接后：
//   - 双方都订阅 "ping/+" 并周期发布 "ping/<self_tag>"；统计收到的“对端”消息，
//     验证 pub/sub 双向送达；
//   - 双方各提供一个 RPC 服务 "echo-<self_tag>"，并只调用对端的 "echo-<peer_tag>"。
//     因为本节点不提供被调用的服务，任何成功调用必然是跨机 RPC（DESIGN §8）。
//
// 用法：
//   comm_demo <self_tag> <peer_tag> <listen> <connect> <seconds>
//     self_tag / peer_tag : 短标识，如 pc / dev
//     listen : "tcp/0.0.0.0:7555" 或 "-"（不监听）
//     connect: "tcp/127.0.0.1:7555" 或 "-"（不连接）
//     seconds: 运行时长
//
// 结尾打印 SUMMARY 并以 0（达标）/1（未达标）退出，便于脚本断言。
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
#include "yymw/rpc_client.h"
#include "yymw/rpc_result.h"
#include "yymw/rpc_server.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

namespace {
bool is_dash(const std::string& s) { return s == "-" || s.empty(); }
}  // namespace

int main(int argc, char** argv)
{
    if (argc < 6) {
        std::fprintf(stderr,
                     "usage: %s <self_tag> <peer_tag> <listen> <connect> <seconds>\n", argv[0]);
        return 2;
    }
    const std::string self_tag = argv[1];
    const std::string peer_tag = argv[2];
    const std::string listen = argv[3];
    const std::string connect = argv[4];
    const int seconds = std::atoi(argv[5]);

    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "demo-" + self_tag;
    if (!is_dash(listen)) {
        cfg.listen_endpoint = listen;
    }
    if (!is_dash(connect)) {
        cfg.connect_endpoint = connect;
    }
    // 跨机验证：关闭同机专属能力，纯走网络（TCP 可靠通道）。
    cfg.shm.mode = yymw::ShmMode::Disabled;
    cfg.registry.enabled = false;
    cfg.discovery.enabled = false;

    auto mw = std::make_unique<yymw::Middleware>();
    if (!mw->initialize(cfg)) {
        std::fprintf(stderr, "[%s] initialize failed\n", self_tag.c_str());
        return 3;
    }

    const std::string sub_topic = "ping/*";  // zenoh 风格通配符（DESIGN §5.3），恰好匹配一层
    const std::string pub_topic = "ping/" + self_tag;
    const std::string peer_pub_topic = "ping/" + peer_tag;
    const std::string svc_name = "echo-" + self_tag;
    const std::string call_svc = "echo-" + peer_tag;

    // ---- 订阅：统计来自对端的 pub 消息 ----
    std::atomic<long> peer_pub_recv{0};
    std::atomic<long> total_recv{0};
    auto sub = mw->create_subscriber(sub_topic, [&](const yymw::Message& m) {
        total_recv.fetch_add(1);
        if (m.topic() == peer_pub_topic) {
            long n = peer_pub_recv.fetch_add(1) + 1;
            if (n <= 3) {
                std::printf("[%s] RECV pub: topic=%s payload=%.*s\n", self_tag.c_str(),
                            m.topic().c_str(), static_cast<int>(m.size()),
                            static_cast<const char*>(m.data()));
            }
        }
    });

    // ---- RPC 服务端：提供 echo-<self_tag> ----
    std::atomic<long> svc_calls{0};
    auto server = mw->create_rpc_server(
        svc_name, [&svc_calls, &svc_name](const std::string& req) {
            svc_calls.fetch_add(1);
            return svc_name + ":" + req;
        });

    // ---- 发布者 + RPC 客户端 ----
    auto pub = mw->create_publisher(pub_topic);
    auto client = mw->create_rpc_client(call_svc);

    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    std::atomic<long> rpc_ok{0};
    std::atomic<long> rpc_attempt{0};
    int seq = 0;
    while (std::chrono::steady_clock::now() < t_end) {
        ++seq;
        std::string payload = "from=" + self_tag + " seq=" + std::to_string(seq);
        pub->publish(payload);

        // 只调用对端服务（本节点不提供 call_svc）→ 成功即跨机 RPC。
        yymw::RpcResult r;
        rpc_attempt.fetch_add(1);
        if (client->call("hi-" + self_tag + "-" + std::to_string(seq), r, 2000) && r.ok() &&
            r.value == call_svc + ":hi-" + self_tag + "-" + std::to_string(seq)) {
            long n = rpc_ok.fetch_add(1) + 1;
            if (n <= 3) {
                std::printf("[%s] RPC ok via peer: req=%s rep=%s\n", self_tag.c_str(),
                            payload.c_str(), r.value.c_str());
            }
        }
        std::this_thread::sleep_for(400ms);
    }

    // 收尾：排空并打印统计。
    mw->flush(1000);
    auto stats = mw->stats();
    std::printf(
        "SUMMARY self=%s peer_pub_recv=%ld rpc_ok=%ld/%ld svc_calls=%ld "
        "tcp_sent=%llu tcp_recv=%llu peers=%llu\n",
        self_tag.c_str(), peer_pub_recv.load(), rpc_ok.load(), rpc_attempt.load(),
        svc_calls.load(), static_cast<unsigned long long>(stats.tcp_sent),
        static_cast<unsigned long long>(stats.tcp_recv),
        static_cast<unsigned long long>(stats.peers_connected));

    const bool pass = peer_pub_recv.load() >= 3 && rpc_ok.load() >= 3;
    std::printf("[%s] %s\n", self_tag.c_str(), pass ? "PASS" : "FAIL");

    client->shutdown();
    server->shutdown();
    sub->shutdown();
    pub->shutdown();
    mw->shutdown();
    return pass ? 0 : 1;
}
