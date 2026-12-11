// =============================================================================
// router_video_demo — yymw-router 核心价值演示（DESIGN §18 / ROADMAP OPT-05）。
// 场景：A 系统 1 个节点向 B 系统多个节点传输视频帧（1MB 级大帧）：
//   曾经：某订阅节点收网络再共享内存转发（要写业务代码），或 N 订阅 = N 份 TCP；
//   现在：数据只发一份给 router，router 在系统内扇出。
// 历史回看语义（DESIGN §18.4）：分块消息（大帧）不入历史——单条 chunk 碎片
//   无法独立回放；小消息（< 分块阈值）整包备份、迟加入节点可回放。本 demo
//   的 joiner 角色即验证该语义：video/raw 大帧不入历史，video/meta 小帧可回放。
// 四个角色（多台机器或多进程均可，经 beacon 零配置组网）：
//   router_video_demo router  [--peer ip:port ...]     # 中心节点（常驻）
//   router_video_demo pub     [--peer ip:port ...]     # 发布 20 帧 1MB "视频帧" + 1 条小帧元数据
//   router_video_demo sub     [--peer ip:port ...]     # 接收并逐帧校验（×N 并发）
//   router_video_demo joiner  [--peer ip:port ...]     # 迟到者：回放小帧历史，验证大帧不入历史
// 验证序（单机跑通即体现价值）：先 router → 2×sub → pub（发完即退出）→ joiner。
// 每个角色自校验并以 PASS/FAIL 退出（0/非 0）。
// =============================================================================
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "yymw/config.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

namespace {

constexpr int kFrames = 20;                        // 视频帧数
constexpr std::size_t kFrameSize = 1ull << 20;     // 1MB/帧（演示值）
const char* kTopic = "video/raw";
const char* kTopicMeta = "video/meta";             // 小帧元数据（可入历史回放）
const char* kReady = "video/ready";

std::atomic<bool> g_stop{false};
void onSig(int) { g_stop.store(true); }

std::string makePayload(int i)
{
    std::string s(kFrameSize, '\0');
    const std::uint8_t seed = static_cast<std::uint8_t>(i * 31 + 7);
    for (std::size_t j = 0; j < s.size(); ++j) {
        s[j] = static_cast<char>(seed + (j & 0xFF));
    }
    // 帧头携带帧号，便于 joiner 校验历史完整性
    const std::string tag = "f" + std::to_string(i) + ":";
    std::memcpy(s.data(), tag.data(), tag.size());
    return s;
}

int frameNo(const std::string& payload)
{
    if (payload.size() < 3 || payload[0] != 'f')
        return -1;
    const std::size_t colon = payload.find(':');
    if (colon == std::string::npos)
        return -1;
    return std::atoi(payload.substr(1, colon - 1).c_str());
}

// 小端读写的 QueryHistory 线格式（与 libyymw router 内建服务一致）
void putU16(std::string& s, std::uint16_t v)
{
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void putU32(std::string& s, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
void putU64(std::string& s, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
std::uint16_t getU16(const char* p)
{
    return static_cast<std::uint16_t>(
        (static_cast<std::uint8_t>(p[1]) << 8) | static_cast<std::uint8_t>(p[0]));
}
std::uint32_t getU32(const char* p)
{
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
        v |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[i])) << (8 * i);
    return v;
}
std::uint64_t getU64(const char* p)
{
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[i])) << (8 * i);
    return v;
}

std::string buildQuery(const std::string& topic, std::uint64_t before_seq)
{
    std::string req;
    putU16(req, static_cast<std::uint16_t>(topic.size()));
    req += topic;
    putU64(req, 0);           // start_ms
    putU64(req, 0);           // stop_ms
    putU64(req, before_seq);  // 0 = 全部历史
    putU32(req, 0);           // limit
    req.push_back('\x00');    // last_only
    putU64(req, 0);           // max_bytes（历史帧可能很大：0=不限）
    return req;
}

std::vector<std::string> parseReply(const std::string& rep)
{
    std::vector<std::string> out;
    if (rep.size() < 5)
        return out;
    std::size_t off = 1;  // truncated
    const std::uint32_t count = getU32(rep.data() + off);
    off += 4;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (off + 2 > rep.size())
            break;
        const std::uint16_t n = getU16(rep.data() + off);
        off += 2 + n;  // src_uuid
        off += 8;      // seq
        off += 8;      // ts
        if (off + 4 > rep.size())
            break;
        const std::uint32_t len = getU32(rep.data() + off);
        off += 4;
        if (off + len > rep.size())
            break;
        out.emplace_back(rep.data() + off, len);
        off += len;
    }
    return out;
}

yymw::Config baseCfg(const char* name, const std::vector<std::string>& peers)
{
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.node_name = name;
    cfg.discovery.unicast_peers = peers;  // 空 = 走默认组播 beacon
    return cfg;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: %s router|pub|sub|joiner [--peer ip:port ...]\n",
                    argv[0]);
        return 2;
    }
    const std::string role = argv[1];
    std::vector<std::string> peers;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--peer") == 0 && i + 1 < argc)
            peers.push_back(argv[++i]);
    }

    std::signal(SIGINT, onSig);
    std::signal(SIGTERM, onSig);

    // ---- router：中心节点（固定 relay + 历史回看 + 控制面）----
    if (role == "router") {
        yymw::Config cfg = baseCfg("rvd-router", peers);
        cfg.node_role.router = true;
        cfg.router.enabled = true;
        cfg.router.control_services = true;
        cfg.history.patterns = { "video/**" };
        cfg.history.depth = kFrames * 4;
        cfg.history.ttl_ms = 0;
        if (const char* fo = std::getenv("RVD_FANOUT"))
            cfg.relay.fanout = fo;  // shm|copy 实验性切换
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        CHECK(mw.enableDiscovery("role=yymw-router", nullptr, nullptr));
        std::printf("[router] started node=%s (Ctrl-C to stop)\n",
                    mw.stats().node_id.c_str());
        while (!g_stop.load()) {
            std::this_thread::sleep_for(2000ms);
            auto st = mw.stats();
            std::printf("[router] peers=%llu fanout_sent=%llu fanout_dropped=%llu "
                        "history_stored=%llu evicted=%llu\n",
                        static_cast<unsigned long long>(st.peers_connected),
                        static_cast<unsigned long long>(st.relay_fanout_sent),
                        static_cast<unsigned long long>(st.relay_fanout_dropped),
                        static_cast<unsigned long long>(st.history_stored),
                        static_cast<unsigned long long>(st.history_evicted));
        }
        // 打印最终指标供核对（价值点：只有一份上游 TCP + N 路扇出）
        auto st = mw.stats();
        std::printf("[router] final: fanout_sent=%llu direct_fallback=%llu\n",
                    static_cast<unsigned long long>(st.relay_fanout_sent),
                    static_cast<unsigned long long>(st.relay_direct_fallback));
        mw.shutdown();
        std::printf("PASS router\n");
        return 0;
    }

    // ---- pub：A 系统视频源 ----
    if (role == "pub") {
        yymw::Config cfg = baseCfg("rvd-pub", peers);
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        CHECK(mw.enableDiscovery("", nullptr, nullptr));
        std::atomic<int> ready{0};
        auto subReady = mw.createSubscriber(
            kReady,
            [&ready](const yymw::Message&) { ready.fetch_add(1); });
        CHECK(subReady != nullptr);
        // 等待订阅链路建立（router 聚合 SUB 送达本端）后再发布
        std::printf("[pub] waiting 3s for subscription settle...\n");
        std::this_thread::sleep_for(3000ms);
        auto pub = mw.createPublisher(kTopic);
        CHECK(pub != nullptr);
        for (int i = 0; i < kFrames; ++i) {
            const std::string p = makePayload(i);
            CHECK(pub->publish(p.data(), p.size()));
            std::this_thread::sleep_for(20ms);  // 模拟 50fps
        }
        // 小帧元数据（< 分块阈值）：整包备份进历史，joiner 可回放
        auto metaPub = mw.createPublisher(kTopicMeta);
        CHECK(metaPub != nullptr);
        std::string meta = "meta:frames=" + std::to_string(kFrames)
                           + ",size=" + std::to_string(kFrameSize);
        CHECK(metaPub->publish(meta));
        mw.flush(1000);
        std::this_thread::sleep_for(500ms);
        mw.shutdown();
        std::printf("PASS pub (%d frames of %zu bytes)\n", kFrames, kFrameSize);
        return 0;
    }

    // ---- sub：B 系统接收节点（可并发多个）----
    if (role == "sub") {
        yymw::Config cfg = baseCfg("rvd-sub", peers);
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        CHECK(mw.enableDiscovery("", nullptr, nullptr));
        std::set<int> seen;
        std::mutex m;
        auto sub = mw.createSubscriber(
            kTopic,
            [&seen, &m](const yymw::Message& msg) {
                const std::string s(static_cast<const char*>(msg.data()),
                                    msg.size());
                const int no = frameNo(s);
                std::lock_guard<std::mutex> lk(m);
                seen.insert(no);
            });
        CHECK(sub != nullptr);
        auto readyPub = mw.createPublisher(kReady);
        if (readyPub)
            readyPub->publish("ready");
        // 收帧直至齐 20 帧或 30s 超时
        bool complete = false;
        for (int t = 0; t < 300 && !g_stop.load(); ++t) {
            {
                std::lock_guard<std::mutex> lk(m);
                complete = seen.size() >= static_cast<std::size_t>(kFrames);
            }
            if (complete)
                break;
            std::this_thread::sleep_for(100ms);
        }
        std::lock_guard<std::mutex> lk(m);
        std::printf("[sub] received %zu/%d distinct frames\n", seen.size(),
                    kFrames);
        mw.shutdown();
        if (!complete) {
            std::printf("FAIL sub (incomplete)\n");
            return 1;
        }
        std::printf("PASS sub\n");
        return 0;
    }

    // ---- joiner：迟加入节点，向 router 回放历史 ----
    // 历史回看语义：小帧（video/meta）整包备份可回放；大帧（video/raw）走
    // 分块路径，碎片不入历史（视频帧体积本就无法在 router 内存中回放）。
    if (role == "joiner") {
        yymw::Config cfg = baseCfg("rvd-joiner", peers);
        yymw::Middleware mw;
        CHECK(mw.initialize(cfg));
        CHECK(mw.enableDiscovery("", nullptr, nullptr));
        auto client = mw.createRpcClient("yymw.router.QueryHistory");
        CHECK(client != nullptr);
        if (!client->waitForService(8000)) {
            std::printf("FAIL joiner (no router in 8s)\n");
            return 1;
        }
        // 小帧历史：video/meta 应有 1 条整包条目
        auto repMeta = client->call(buildQuery(kTopicMeta, 0), 10000);
        auto metas = parseReply(repMeta);
        bool metaOk = metas.size() == 1
                      && metas[0].rfind("meta:", 0) == 0;
        // 大帧排除：video/raw 分块碎片不入历史 → 0 条
        auto repRaw = client->call(buildQuery(kTopic, 0), 10000);
        auto raws = parseReply(repRaw);
        bool rawOk = raws.empty();
        std::printf("[joiner] meta replay: %zu entry(ies) ok=%d; "
                    "video/raw history: %zu entry(ies) (big frames excluded, "
                    "expect 0) ok=%d\n",
                    metas.size(), metaOk ? 1 : 0, raws.size(), rawOk ? 1 : 0);
        mw.shutdown();
        if (!metaOk || !rawOk) {
            std::printf("FAIL joiner (history semantics)\n");
            return 1;
        }
        std::printf("PASS joiner (small-frame history replay + big-frame "
                    "exclusion)\n");
        return 0;
    }

    std::printf("unknown role '%s'\n", role.c_str());
    return 2;
}
