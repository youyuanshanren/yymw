// 线协议帧编解码单测（DESIGN §6.1）：往返一致、CRC 校验、畸形长度防护、NeedMore。
#include <cstdint>
#include <cstdio>
#include <string>

#include "frame_codec.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using namespace yymw::core;

int main()
{
    const std::size_t maxf = 1u << 20;

    // ---- 基础帧往返 ----
    Frame in;
    in.type = MSG_DATA;
    in.flags = 3;
    in.corr_id = 0xDEADBEEF;
    in.seq = 123456;
    in.topic = "sensor/temp";
    in.payload = std::string("hello yymw core backend");

    std::string bytes = encode_frame(in);
    CHECK(bytes.size() == kFrameHeaderSize + in.topic.size() + in.payload.size());

    Frame out;
    std::size_t consumed = 0;
    CHECK(decode_frame(bytes.data(), bytes.size(), maxf, out, consumed) == DecodeStatus::Ok);
    CHECK(consumed == bytes.size());
    CHECK(out.type == in.type);
    CHECK(out.flags == in.flags);
    CHECK(out.corr_id == in.corr_id);
    CHECK(out.seq == in.seq);
    CHECK(out.topic == in.topic);
    CHECK(out.payload == in.payload);

    // ---- 空 topic / 空 payload ----
    Frame e;
    e.type = MSG_PING;
    std::string eb = encode_frame(e);
    Frame eo;
    CHECK(decode_frame(eb.data(), eb.size(), maxf, eo, consumed) == DecodeStatus::Ok);
    CHECK(eo.type == MSG_PING && eo.topic.empty() && eo.payload.empty());

    // ---- 数据不足 NeedMore ----
    {
        Frame f;
        f.type = MSG_DATA;
        f.topic = "a/b";
        f.payload = std::string(100, 'x');
        std::string b = encode_frame(f);
        Frame o;
        CHECK(decode_frame(b.data(), b.size() - 1, maxf, o, consumed) == DecodeStatus::NeedMore);
        CHECK(consumed == 0);
    }

    // ---- CRC 损坏被拒 ----
    {
        std::string b = encode_frame(in);
        b[b.size() - 1] = static_cast<char>(b[b.size() - 1] ^ 0xFF);
        Frame o;
        CHECK(decode_frame(b.data(), b.size(), maxf, o, consumed) == DecodeStatus::Bad);
    }

    // ---- magic 损坏被拒 ----
    {
        std::string b = encode_frame(in);
        b[0] = static_cast<char>(b[0] ^ 0x55);
        Frame o;
        CHECK(decode_frame(b.data(), b.size(), maxf, o, consumed) == DecodeStatus::Bad);
    }

    // ---- 畸形长度头防护（超 max_frame → Bad，不撑爆内存）----
    {
        std::string b = encode_frame(in);
        // payload_len 位于头部偏移 16
        b[16] = static_cast<char>(0xFF);
        b[17] = static_cast<char>(0xFF);
        b[18] = static_cast<char>(0xFF);
        b[19] = static_cast<char>(0xFF);
        Frame o;
        CHECK(decode_frame(b.data(), b.size(), maxf, o, consumed) == DecodeStatus::Bad);
    }

    // ---- 两帧粘连：逐帧消费 ----
    {
        std::string s = encode_frame(in);
        Frame in2 = in;
        in2.topic = "a/2";
        in2.payload = "second";
        s += encode_frame(in2);
        std::size_t off = 0;
        Frame a, bfr;
        CHECK(decode_frame(s.data() + off, s.size() - off, maxf, a, consumed) == DecodeStatus::Ok);
        off += consumed;
        CHECK(decode_frame(s.data() + off, s.size() - off, maxf, bfr, consumed) == DecodeStatus::Ok);
        CHECK(bfr.topic == "a/2" && bfr.payload == "second");
        off += consumed;
        CHECK(off == s.size());
    }

    // ---- HELLO 载荷往返 ----
    {
        std::string uuid = Uuid::random().hex();
        std::string p = encode_hello("node-A", uuid, "host-1", kCapShm | kCapMcast, "tcp/1.2.3.4:7447");
        HelloInfo h;
        CHECK(decode_hello(p, h));
        CHECK(h.name == "node-A");
        CHECK(h.uuid_hex == uuid);
        CHECK(h.host_id == "host-1");
        CHECK(h.caps == (kCapShm | kCapMcast));
        CHECK(h.endpoint == "tcp/1.2.3.4:7447");
    }

    // ---- SUB 载荷往返 ----
    {
        std::string p = encode_sub("a/**/b", 1, kTransTcp | kTransUdp, 7, 500);
        SubInfo s;
        CHECK(decode_sub(p, s));
        CHECK(s.pattern == "a/**/b");
        CHECK(s.reliability == 1);
        CHECK(s.transports == (kTransTcp | kTransUdp));
        CHECK(s.priority == 7);
        CHECK(s.deadline_ms == 500);
    }

    // ---- UNSUB 往返 ----
    {
        std::string pat;
        CHECK(decode_unsub(encode_unsub("x/y"), pat));
        CHECK(pat == "x/y");
    }

    // ---- DATA 载荷（src uuid + body）----
    {
        std::string uuid = Uuid::random().hex();
        std::string body = "sensor-payload-0123456789";
        std::string p = encode_data_payload(uuid, body.data(), body.size());
        std::string src, got;
        CHECK(split_data_payload(p, src, got));
        CHECK(src == uuid);
        CHECK(got == body);
    }

    std::printf("test_frame_codec: OK\n");
    return 0;
}
