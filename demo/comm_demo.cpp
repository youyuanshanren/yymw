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
bool isDash(const std::string& s) { return s == "-" || s.empty(); }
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

    yymw::Config cfg = yymw::Config::createDefault();
    cfg.node_name = "demo-" + self_tag;
    if (!isDash(listen)) {
        cfg.listen_endpoint = listen;
    }
    if (!isDash(connect)) {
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

    const std::string sub_topic = "ping/*";  // 层级通配符（DESIGN §5.3），恰好匹配一层
    const std::string pub_topic = "ping/" + self_tag;
    const std::string peer_pub_topic = "ping/" + peer_tag;
    const std::string svc_name = "echo-" + self_tag;
    const std::string call_svc = "echo-" + peer_tag;

    // ---- 订阅：统计来自对端的 pub 消息 ----
    std::atomic<long> peer_pub_recv{0};
    std::atomic<long> total_recv{0};
    auto sub = mw->createSubscriber(sub_topic, [&](const yymw::Message& m) {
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
    auto server = mw->createRpcServer(
        svc_name, [&svc_calls, &svc_name](const std::string& req) {
            svc_calls.fetch_add(1);
            return svc_name + ":" + req;
        });

    // ---- 发布者 + RPC 客户端 ----
    auto pub = mw->createPublisher(pub_topic);
    auto client = mw->createRpcClient(call_svc);
    // 等对端服务通告到达（replaySvcsTo），否则首个跨机调用会返回 NoService
    // （DESIGN §8/§13.3）。
    if (!client->waitForService(5000)) {
        std::fprintf(stderr, "[%s] service %s not ready within 5s\n", self_tag.c_str(),
                     call_svc.c_str());
    }

    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    std::atomic<long> rpc_ok{0};
    std::atomic<long> rpc_attempt{0};
    std::atomic<long> rpc_offline{0};  // 对端未上线/已下线（NoService）
    std::atomic<long> rpc_fail{0};     // 真实失败：超时/对端错误/传输错误/应答不符
    int seq = 0;
    while (std::chrono::steady_clock::now() < t_end) {
        ++seq;
        std::string payload = "from=" + self_tag + " seq=" + std::to_string(seq);
        pub->publish(payload);

        // 只调用对端服务（本节点不提供 call_svc）→ 成功即跨机 RPC。
        yymw::RpcResult r;
        const std::string req = "hi-" + self_tag + "-" + std::to_string(seq);
        rpc_attempt.fetch_add(1);
        const bool called = client->call(req, r, 2000);
        if (called && r.ok() && r.value == call_svc + ":" + req) {
            long n = rpc_ok.fetch_add(1) + 1;
            if (n <= 3) {
                std::printf("[%s] RPC ok via peer: req=%s rep=%s\n", self_tag.c_str(),
                            payload.c_str(), r.value.c_str());
            }
        } else if (r.status == yymw::RpcStatus::NoService) {
            // 对端尚未上线或已退出（窗口边界），不计为传输失败。
            rpc_offline.fetch_add(1);
        } else {
            long n = rpc_fail.fetch_add(1) + 1;
            if (n <= 3) {
                std::printf("[%s] RPC FAIL: req=%s status=%d err=%s\n", self_tag.c_str(),
                            req.c_str(), static_cast<int>(r.status), r.error.c_str());
            }
        }
        std::this_thread::sleep_for(400ms);
    }

    // 收尾：排空并打印统计。
    mw->flush(1000);
    auto stats = mw->stats();
    const long attempts = rpc_attempt.load();
    const long ok       = rpc_ok.load();
    const long offline  = rpc_offline.load();
    const long failed   = rpc_fail.load();
    const double fail_rate =
        attempts > 0 ? 100.0 * static_cast<double>(failed) / static_cast<double>(attempts) : 0.0;
    std::printf(
        "SUMMARY self=%s peer_pub_recv=%ld rpc_ok=%ld/%ld rpc_offline=%ld rpc_fail=%ld "
        "(%.1f%%) svc_calls=%ld tcp_sent=%llu tcp_recv=%llu peers=%llu\n",
        self_tag.c_str(), peer_pub_recv.load(), ok, attempts, offline, failed, fail_rate,
        svc_calls.load(), static_cast<unsigned long long>(stats.tcp_sent),
        static_cast<unsigned long long>(stats.tcp_recv),
        static_cast<unsigned long long>(stats.peers_connected));

    // 收紧阈值：出现任何一次真实失败（超时/对端错误/传输错误/应答不符）即 FAIL，
    // 避免旧的 ">=3" 宽松阈值掩盖失败率；对端未上线/已下线导致的 NoService 单独
    // 计数（rpc_offline）并打印，便于人工核对窗口边界。
    const bool pass = peer_pub_recv.load() >= 3 && ok > 0 && failed == 0;
    std::printf("[%s] %s\n", self_tag.c_str(), pass ? "PASS" : "FAIL");

    client->shutdown();
    server->shutdown();
    sub->shutdown();
    pub->shutdown();
    mw->shutdown();
    return pass ? 0 : 1;
}
