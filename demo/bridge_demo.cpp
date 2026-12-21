// =============================================================================
// bridge_demo —— 跨子网桥接验证（Linux 单机当网关，桥接 Android 与 Windows）。
//
// 场景：Linux 主机双网卡——
//   - USB RNDIS（192.168.42.1）↔ Android（192.168.42.129）
//   - 局域网（10.75.50.193）↔ Windows（10.75.50.208）
// Android 与 Windows 不在同一子网、无法直接互通。Linux 上跑一个 yymw-router
// （router 角色 + 固定 relay），Android / Windows 各跑一个业务节点，经静态
// connect_endpoint 连到 Linux router，router 按 system_id 差异做跨系统中继：
//   Android pub → router → Windows sub，Windows pub → router → Android sub。
//
// 三个角色（Linux / Android / Windows 上各自运行其一）：
//   bridge_demo router  [--listen tcp/0.0.0.0:7447]
//   bridge_demo pub    --connect tcp/<linux_ip>:7447 [--count N] [--tag NAME]
//   bridge_demo sub    --connect tcp/<linux_ip>:7447 [--expect N] [--tag NAME]
//
// pub 发布 N 条 "bridge/data"（payload 带 tag + 序号）；sub 订阅 "bridge/data"
// 统计收到的条数并校验 payload 完整性。期望 N 条全部到达即 PASS。
// 验证双向：pub 跑在 Android、sub 跑在 Windows（正向）；再 pub 跑在 Windows、
// sub 跑在 Android（反向）。
// =============================================================================
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

namespace {

std::string g_tag = "node";

struct SubArgs
{
    std::string connect;
    int expect   = 20;
    std::string tag;
};

struct PubArgs
{
    std::string connect;
    int count     = 20;
    std::string tag;
};

bool parseSubArgs(int argc, char** argv, SubArgs* a)
{
    for (int i = 2; i < argc; ++i) {
        const std::string s = argv[i];
        if (s == "--connect" && i + 1 < argc) {
            a->connect = argv[++i];
        } else if (s == "--expect" && i + 1 < argc) {
            a->expect = std::atoi(argv[++i]);
        } else if (s == "--tag" && i + 1 < argc) {
            a->tag = argv[++i];
        } else {
            return false;
        }
    }
    return !a->connect.empty();
}

bool parsePubArgs(int argc, char** argv, PubArgs* a)
{
    for (int i = 2; i < argc; ++i) {
        const std::string s = argv[i];
        if (s == "--connect" && i + 1 < argc) {
            a->connect = argv[++i];
        } else if (s == "--count" && i + 1 < argc) {
            a->count = std::atoi(argv[++i]);
        } else if (s == "--tag" && i + 1 < argc) {
            a->tag = argv[++i];
        } else {
            return false;
        }
    }
    return !a->connect.empty();
}

// 业务节点配置：静态连到 Linux router，纯网络（关 SHM/注册表/发现），
// system_id 显式区分 Android / Windows 两侧（router 据此做跨系统中继）。
yymw::Config makeClientCfg(const std::string& system_id, const std::string& connect)
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name        = "bridge-" + system_id;
    c.node_role.system_id = system_id;
    c.connect_endpoint    = connect;
    c.shm.mode            = yymw::ShmMode::Disabled;
    c.registry.enabled    = false;
    c.discovery.enabled   = false;
    return c;
}

// router 配置：router 角色 + 固定 relay，监听 0.0.0.0（双网卡均可连）。
yymw::Config makeRouterCfg(const std::string& listen)
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name        = "bridge-router";
    c.node_role.router = true;
    c.router.enabled   = true;
    c.router.advertise = false;  // 业务节点走静态 connect，不依赖 beacon
    c.relay.enabled    = true;
    c.relay.fanout     = "copy";  // 跨系统必然走拷贝转发
    c.listen_endpoint  = listen;
    c.shm.mode         = yymw::ShmMode::Disabled;
    c.registry.enabled = false;
    c.discovery.enabled = false;
    return c;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: %s router [--listen tcp/0.0.0.0:7447]\n"
                     "       %s pub --connect tcp/<ip>:port [--count N] [--tag NAME]\n"
                     "       %s sub --connect tcp/<ip>:port [--expect N] [--tag NAME]\n",
                     argv[0], argv[0], argv[0]);
        return 2;
    }
    const std::string role = argv[1];

    if (role == "router") {
        std::string listen = "tcp/0.0.0.0:7447";
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
                listen = argv[++i];
            }
        }
        yymw::Config cfg = makeRouterCfg(listen);
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        std::printf("[router] started listen=%s (Ctrl-C to stop)\n", listen.c_str());
        for (;;) {
            std::this_thread::sleep_for(1000ms);
            auto st = mw.stats();
            std::printf("[router] peers=%llu fanout_sent=%llu fanout_dropped=%llu\n",
                        static_cast<unsigned long long>(st.peers_connected),
                        static_cast<unsigned long long>(st.relay_fanout_sent),
                        static_cast<unsigned long long>(st.relay_fanout_dropped));
        }
    }

    if (role == "pub") {
        PubArgs a;
        if (!parsePubArgs(argc, argv, &a)) {
            std::fprintf(stderr, "pub: missing --connect\n");
            return 2;
        }
        if (!a.tag.empty()) {
            g_tag = a.tag;
        }
        yymw::Config cfg = makeClientCfg("pubsys", a.connect);
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        auto pub = mw.createPublisher("bridge/data");
        CHECK(pub != nullptr);
        // 等 router 建连（connect_endpoint 持久重连，短暂等待即可）
        std::this_thread::sleep_for(1500ms);
        for (int i = 0; i < a.count; ++i) {
            std::string payload = g_tag + ":" + std::to_string(i);
            CHECK(pub->publish(payload));
            std::this_thread::sleep_for(20ms);
        }
        mw.flush(2000);
        std::printf("PASS pub sent=%d tag=%s\n", a.count, g_tag.c_str());
        mw.shutdown();
        return 0;
    }

    if (role == "sub") {
        SubArgs a;
        if (!parseSubArgs(argc, argv, &a)) {
            std::fprintf(stderr, "sub: missing --connect\n");
            return 2;
        }
        if (!a.tag.empty()) {
            g_tag = a.tag;
        }
        yymw::Config cfg = makeClientCfg("subsys", a.connect);
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        std::mutex m;
        std::vector<std::string> got;
        auto sub = mw.createSubscriber(
            "bridge/data", [&](const yymw::Message& msg) {
                std::string s(static_cast<const char*>(msg.data()), msg.size());
                std::lock_guard<std::mutex> lk(m);
                got.push_back(std::move(s));
            });
        CHECK(sub != nullptr);
        // 等待 pub 端发布（pub 先启动并 sleep 1.5s，这里再等 --expect 全部到达）
        const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(m);
                if (static_cast<int>(got.size()) >= a.expect) {
                    break;
                }
            }
            if (std::chrono::steady_clock::now() > t_end) {
                break;
            }
            std::this_thread::sleep_for(100ms);
        }
        std::lock_guard<std::mutex> lk(m);
        // 校验：收到条数 == expect，且序号 0..N-1 各一次（payload 形如
        // "<任意tag>:<序号>"，只校验序号完整性，不依赖对端 tag 命名）。
        bool ok = static_cast<int>(got.size()) == a.expect;
        for (int i = 0; ok && i < a.expect; ++i) {
            const std::string suffix = ":" + std::to_string(i);
            bool found = false;
            for (const auto& s : got) {
                if (s.size() > suffix.size()
                    && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                ok = false;
            }
        }
        std::printf("sub received=%zu expect=%d -> %s\n", got.size(), a.expect,
                    ok ? "PASS" : "FAIL");
        mw.shutdown();
        return ok ? 0 : 1;
    }

    std::fprintf(stderr, "unknown role '%s'\n", role.c_str());
    return 2;
}
