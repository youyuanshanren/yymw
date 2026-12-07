// 数据报分块单测（DESIGN §5.6）：往返、乱序、重复块、CRC 损坏、chunk_count 上限、超时淘汰。
#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "chunker.h"
#include "common.h"

using namespace yymw::core;

static std::string make_frame(std::size_t n)
{
    std::string s;
    s.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>((i * 31 + 7) & 0xff);
    }
    return s;
}

TEST_CASE( "chunker: multi-chunk round-trip" )
{
    const std::string src = "0123456789abcdef0123456789abcdef";

    DatagramSplitter sp(1400);
    auto frame = make_frame(5000);
    auto dgrams = sp.split(src, frame);
    CHECK(dgrams.size() >= 4);
    for (auto& d : dgrams) {
        CHECK(d.size() <= 1400);
    }
    DatagramReassembler rs;
    std::string out;
    int rc = 0;
    for (auto& d : dgrams) {
        rc = rs.feed(d.data(), d.size(), out);
    }
    CHECK(rc == 1);
    CHECK(out == frame);
    CHECK(rs.reassembled() == 1);
}

TEST_CASE( "chunker: single small chunk round-trip" )
{
    const std::string src = "0123456789abcdef0123456789abcdef";

    DatagramSplitter sp(1400);
    auto frame = make_frame(100);
    auto dgrams = sp.split(src, frame);
    CHECK(dgrams.size() == 1);
    DatagramReassembler rs;
    std::string out;
    CHECK(rs.feed(dgrams[0].data(), dgrams[0].size(), out) == 1);
    CHECK(out == frame);
}

TEST_CASE( "chunker: out-of-order chunks reassemble" )
{
    const std::string src = "0123456789abcdef0123456789abcdef";

    DatagramSplitter sp(1400);
    auto frame = make_frame(4200);
    auto d = sp.split(src, frame);
    std::reverse(d.begin(), d.end());
    DatagramReassembler rs;
    std::string out;
    int rc = 0;
    for (auto& x : d) {
        rc = rs.feed(x.data(), x.size(), out);
    }
    CHECK(rc == 1);
    CHECK(out == frame);
}

TEST_CASE( "chunker: duplicate chunk counted" )
{
    const std::string src = "0123456789abcdef0123456789abcdef";

    DatagramSplitter sp(1400);
    auto frame = make_frame(3000);
    auto d = sp.split(src, frame);
    DatagramReassembler rs;
    std::string out;
    rs.feed(d[0].data(), d[0].size(), out);
    rs.feed(d[0].data(), d[0].size(), out);  // 重复
    CHECK(rs.duplicate_chunks() == 1);
    int rc = 0;
    for (std::size_t i = 1; i < d.size(); ++i) {
        rc = rs.feed(d[i].data(), d[i].size(), out);
    }
    CHECK(rc == 1);
    CHECK(out == frame);
}

TEST_CASE( "chunker: crc / magic / truncated datagram rejected" )
{
    const std::string src = "0123456789abcdef0123456789abcdef";

    // CRC 损坏
    {
        DatagramSplitter sp(1400);
        auto frame = make_frame(2000);
        auto d = sp.split(src, frame);
        auto bad = d[0];
        bad[bad.size() - 1] = static_cast<char>(bad[bad.size() - 1] ^ 0x5a);  // 翻末字节 payload
        DatagramReassembler rs;
        std::string out;
        CHECK(rs.feed(bad.data(), bad.size(), out) == -1);
        CHECK(rs.malformed() == 1);
    }

    // magic 损坏
    {
        DatagramSplitter sp(1400);
        auto d = sp.split(src, make_frame(1500));
        auto bad = d[0];
        bad[0] = static_cast<char>(bad[0] ^ 0xff);
        DatagramReassembler rs;
        std::string out;
        CHECK(rs.feed(bad.data(), bad.size(), out) == -1);
    }

    // 截断数据报
    {
        DatagramSplitter sp(1400);
        auto d = sp.split(src, make_frame(2000));
        auto trunc = d[0].substr(0, d[0].size() - 5);
        DatagramReassembler rs;
        std::string out;
        CHECK(rs.feed(trunc.data(), trunc.size(), out) == -1);
    }
}

TEST_CASE( "chunker: chunk_count limit and timeout purge" )
{
    const std::string src = "0123456789abcdef0123456789abcdef";

    // chunk_count 上限（构造超 count 的头）
    {
        DatagramReassembler::Options o;
        o.max_chunks = 16;
        DatagramReassembler rs(o);
        std::string d;
        put_u16le(d, kDgramMagic);
        d.push_back(static_cast<char>(kDgramVersion));
        Uuid u = Uuid::from_hex(src);
        d.append(reinterpret_cast<const char*>(u.b.data()), 16);
        put_u32le(d, 1);   // frame_id
        put_u16le(d, 0);   // index
        put_u16le(d, 100); // count > max_chunks
        put_u32le(d, 1);   // payload_len
        std::string payload = "x";
        put_u32le(d, crc32(payload.data(), payload.size()));
        d.append(payload);
        std::string out;
        CHECK(rs.feed(d.data(), d.size(), out) == -1);
        CHECK(rs.malformed() >= 1);
    }

    // 超时淘汰半帧
    {
        DatagramSplitter sp(1400);
        auto frame = make_frame(4000);
        auto d = sp.split(src, frame);
        DatagramReassembler::Options o;
        o.timeout_ms = 20;
        DatagramReassembler rs(o);
        std::string out;
        rs.feed(d[0].data(), d[0].size(), out);  // 只喂第一块
        CHECK(rs.inflight() == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        rs.purge_expired();
        CHECK(rs.dropped_frames() == 1);
    }
}
