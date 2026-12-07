// 线协议帧编解码单测（DESIGN §6.1）：往返一致、CRC 校验、畸形长度防护、NeedMore。
#include <cstdint>
#include <string>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "frame_codec.h"

using namespace yymw::core;

TEST_CASE( "frame codec: basic round-trip" )
{
    const std::size_t maxf = 1u << 20;

    Frame in;
    in.type = MSG_DATA;
    in.flags = 3;
    in.corr_id = 0xDEADBEEF;
    in.seq = 123456;
    in.topic = "sensor/temp";
    in.payload = std::string( "hello yymw core backend" );

    std::string bytes = encode_frame( in );
    CHECK( bytes.size() == kFrameHeaderSize + in.topic.size() + in.payload.size() );

    Frame out;
    std::size_t consumed = 0;
    CHECK( decode_frame( bytes.data(), bytes.size(), maxf, out, consumed ) == DecodeStatus::Ok );
    CHECK( consumed == bytes.size() );
    CHECK( out.type == in.type );
    CHECK( out.flags == in.flags );
    CHECK( out.corr_id == in.corr_id );
    CHECK( out.seq == in.seq );
    CHECK( out.topic == in.topic );
    CHECK( out.payload == in.payload );

    // 空 topic / 空 payload
    Frame e;
    e.type = MSG_PING;
    std::string eb = encode_frame( e );
    Frame eo;
    CHECK( decode_frame( eb.data(), eb.size(), maxf, eo, consumed ) == DecodeStatus::Ok );
    CHECK( eo.type == MSG_PING );
    CHECK( eo.topic.empty() );
    CHECK( eo.payload.empty() );
}

TEST_CASE( "frame codec: needmore / crc / magic / malformed length" )
{
    const std::size_t maxf = 1u << 20;

    Frame in;
    in.type = MSG_DATA;
    in.topic = "sensor/temp";
    in.payload = std::string( "hello yymw core backend" );

    // 数据不足 NeedMore
    {
        Frame f;
        f.type = MSG_DATA;
        f.topic = "a/b";
        f.payload = std::string( 100, 'x' );
        std::string b = encode_frame( f );
        Frame o;
        std::size_t consumed = 0;
        CHECK( decode_frame( b.data(), b.size() - 1, maxf, o, consumed ) == DecodeStatus::NeedMore );
        CHECK( consumed == 0 );
    }

    // CRC 损坏被拒
    {
        std::string b = encode_frame( in );
        b[b.size() - 1] = static_cast<char>( b[b.size() - 1] ^ 0xFF );
        Frame o;
        std::size_t consumed = 0;
        CHECK( decode_frame( b.data(), b.size(), maxf, o, consumed ) == DecodeStatus::Bad );
    }

    // magic 损坏被拒
    {
        std::string b = encode_frame( in );
        b[0] = static_cast<char>( b[0] ^ 0x55 );
        Frame o;
        std::size_t consumed = 0;
        CHECK( decode_frame( b.data(), b.size(), maxf, o, consumed ) == DecodeStatus::Bad );
    }

    // 畸形长度头防护（超 max_frame → Bad，不撑爆内存）
    {
        std::string b = encode_frame( in );
        b[16] = static_cast<char>( 0xFF );
        b[17] = static_cast<char>( 0xFF );
        b[18] = static_cast<char>( 0xFF );
        b[19] = static_cast<char>( 0xFF );
        Frame o;
        std::size_t consumed = 0;
        CHECK( decode_frame( b.data(), b.size(), maxf, o, consumed ) == DecodeStatus::Bad );
    }
}

TEST_CASE( "frame codec: two glued frames consumed one by one" )
{
    const std::size_t maxf = 1u << 20;

    Frame in;
    in.type = MSG_DATA;
    in.topic = "sensor/temp";
    in.payload = std::string( "hello yymw core backend" );

    std::string s = encode_frame( in );
    Frame in2 = in;
    in2.topic = "a/2";
    in2.payload = "second";
    s += encode_frame( in2 );
    std::size_t off = 0;
    Frame a, bfr;
    std::size_t consumed = 0;
    CHECK( decode_frame( s.data() + off, s.size() - off, maxf, a, consumed ) == DecodeStatus::Ok );
    off += consumed;
    CHECK( decode_frame( s.data() + off, s.size() - off, maxf, bfr, consumed ) == DecodeStatus::Ok );
    CHECK( bfr.topic == "a/2" );
    CHECK( bfr.payload == "second" );
    off += consumed;
    CHECK( off == s.size() );
}

TEST_CASE( "frame codec: hello / sub / unsub / data payload round-trips" )
{
    // HELLO 载荷往返
    {
        std::string uuid = Uuid::random().hex();
        std::string p = encode_hello( "node-A", uuid, "host-1", kCapShm | kCapMcast, "tcp/1.2.3.4:7447" );
        HelloInfo h;
        CHECK( decode_hello( p, h ) );
        CHECK( h.name == "node-A" );
        CHECK( h.uuid_hex == uuid );
        CHECK( h.host_id == "host-1" );
        CHECK( h.caps == ( kCapShm | kCapMcast ) );
        CHECK( h.endpoint == "tcp/1.2.3.4:7447" );
    }

    // SUB 载荷往返
    {
        std::string p = encode_sub( "a/**/b", 1, kTransTcp | kTransUdp, 7, 500 );
        SubInfo s;
        CHECK( decode_sub( p, s ) );
        CHECK( s.pattern == "a/**/b" );
        CHECK( s.reliability == 1 );
        CHECK( s.transports == ( kTransTcp | kTransUdp ) );
        CHECK( s.priority == 7 );
        CHECK( s.deadline_ms == 500 );
    }

    // UNSUB 往返
    {
        std::string pat;
        CHECK( decode_unsub( encode_unsub( "x/y" ), pat ) );
        CHECK( pat == "x/y" );
    }

    // DATA 载荷（src uuid + body）
    {
        std::string uuid = Uuid::random().hex();
        std::string body = "sensor-payload-0123456789";
        std::string p = encode_data_payload( uuid, body.data(), body.size() );
        std::string src, got;
        CHECK( split_data_payload( p, src, got ) );
        CHECK( src == uuid );
        CHECK( got == body );
    }
}
