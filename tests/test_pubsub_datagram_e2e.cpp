// M2 数据报通道 e2e：UDP 回环 + AF_UNIX IPC。验证帧经内部数据报分块/重组后
// 精确送达，覆盖大帧（多数据报）与身份（src uuid）透传。DESIGN §5.6/§6.2。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "common.h"
#include "frame_codec.h"
#include "node_context.h"
#include "transport/datagram_transport.h"
#include "transport/ipc_transport.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using namespace yymw;
using namespace yymw::core;

static std::string make_payload(std::size_t n)
{
    std::string s;
    s.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>((i * 13 + 5) & 0xff);
    }
    return s;
}

// 发送一帧：src → dst
static std::string build_data_frame(const std::string& src_uuid, const std::string& topic,
                                    const std::string& body, std::uint64_t seq)
{
    Frame f;
    f.type = MSG_DATA;
    f.seq = seq;
    f.topic = topic;
    f.payload = encode_data_payload(src_uuid, body.data(), body.size());
    return encode_frame(f);
}

// 通用往返：在给定发送/接收 transport 上验证一帧被完整重组并回填内容
template <typename SendT, typename RecvT>
static int run_roundtrip(Config& cfg, SendT& a, RecvT& b, const NodeContext& ctxA,
                         const std::string& dst_node, std::size_t payload_size)
{
    struct Cap
    {
        std::mutex m;
        std::string topic, body, src;
        std::uint64_t seq = 0;
        bool got = false;
    } cap;
    b.set_frame_sink([&](const std::string& node, Frame& f) {
        std::string src, body;
        if (!split_data_payload(f.payload, src, body)) {
            return;
        }
        std::lock_guard<std::mutex> lk(cap.m);
        cap.topic = f.topic;
        cap.body = body;
        cap.src = node;  // transport 报来的 node_id = src uuid
        cap.seq = f.seq;
        cap.got = true;
    });

    const std::string payload = make_payload(payload_size);
    const std::string bytes = build_data_frame(ctxA.uuid_hex, "sensor/big", payload, 42);
    CHECK(a.send_to_node(dst_node, bytes));

    // 轮询等待（recv 线程无 cv）
    bool ok = false;
    for (int i = 0; i < 200 && !ok; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::lock_guard<std::mutex> lk(cap.m);
        ok = cap.got;
    }
    CHECK(ok);
    {
        std::lock_guard<std::mutex> lk(cap.m);
        CHECK(cap.topic == "sensor/big");
        CHECK(cap.body == payload);           // 大帧重组内容一致
        CHECK(cap.src == ctxA.uuid_hex);      // 身份透传（数据报头 src uuid）
        CHECK(cap.seq == 42);
    }
    return 0;
}

int main()
{
    Config cfg = Config::create_default();

    // 两个独立节点身份
    NodeContext ctxA, ctxB;
    ctxA.init(cfg);
    ctxB.init(cfg);
    CHECK(ctxA.uuid_hex != ctxB.uuid_hex);

    // ================= UDP 回环 =================
    {
        DatagramTransport a(ctxA, DatagramTransport::Mode::Udp);
        DatagramTransport b(ctxB, DatagramTransport::Mode::Udp);
        std::uint16_t ap = 0, bp = 0;
        CHECK(a.open_bind("127.0.0.1", 0, &ap));
        CHECK(b.open_bind("127.0.0.1", 0, &bp));
        CHECK(bp > 0);
        // a 知道 b 的单播地址；b 侧身份由数据报头自动携带
        a.add_peer(ctxB.uuid_hex, "127.0.0.1", bp);

        // 小帧
        if (run_roundtrip(cfg, a, b, ctxA, ctxB.uuid_hex, 100) != 0) {
            return 1;
        }
        // 大帧（多数据报，重组）
        if (run_roundtrip(cfg, a, b, ctxA, ctxB.uuid_hex, 20000) != 0) {
            return 1;
        }
        CHECK(a.sent_frames() >= 2);

        a.shutdown();
        b.shutdown();
    }

    // ================= AF_UNIX IPC =================
    {
        IpcTransport a(ctxA);
        IpcTransport b(ctxB);
        std::string apath, bpath;
        CHECK(a.open("", &apath));
        CHECK(b.open("", &bpath));
        CHECK(!bpath.empty());
        a.add_peer(ctxB.uuid_hex, b.bound_path());

        if (run_roundtrip(cfg, a, b, ctxA, ctxB.uuid_hex, 500) != 0) {
            return 1;
        }
        if (run_roundtrip(cfg, a, b, ctxA, ctxB.uuid_hex, 40000) != 0) {
            return 1;  // 跨多数据报重组
        }
        CHECK(a.sent_frames() >= 2);

        a.shutdown();
        b.shutdown();
    }

    // ================= 组播回环（单网卡可跑，IP_MULTICAST_LOOP）=================
    {
        // 固定共享组/端口，两 socket 均 bind 同端口并 join 同组
        const std::uint16_t mport = 47431;
        const std::string group = "239.255.77.88";
        DatagramTransport a(ctxA, DatagramTransport::Mode::Multicast);
        DatagramTransport b(ctxB, DatagramTransport::Mode::Multicast);
        std::uint16_t ap = 0, bp = 0;
        // 组播不可用（无组播路由环境）则跳过，不算失败
        bool oa = a.open_multicast(mport, group, "", &ap);
        bool ob = b.open_multicast(mport, group, "", &bp);
        if (oa && ob) {
            // 小帧
            if (run_roundtrip(cfg, a, b, ctxA, ctxB.uuid_hex, 128) != 0) {
                return 1;
            }
            // 大帧（多数据报重组）
            if (run_roundtrip(cfg, a, b, ctxA, ctxB.uuid_hex, 16000) != 0) {
                return 1;
            }
            CHECK(a.sent_frames() >= 2);
        } else {
            std::printf("test_pubsub_datagram_e2e: multicast unavailable, skipped\n");
        }
        a.shutdown();
        b.shutdown();
    }

    std::printf("test_pubsub_datagram_e2e: all checks passed\n");
    return 0;
}
