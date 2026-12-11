// HistoryStore 内存环形回看缓存单测（DESIGN §18.4）：
//   - depth / max_bytes_per_topic / ttl_ms 三重上限，满则丢最旧并计数；
//   - 查询条件：时间窗、before_seq、limit（取最新侧）、last_only、max_bytes
//     截断（响应 truncated 置位）；
//   - 条目保留原始 (src_uuid, seq)，回放语义与实时流去重兼容；
//   - backlog 概览。
#include <cstring>
#include <string>
#include <vector>

#include "catch.hpp"

#include "backend/core/history_store.h"
#include "yymw/chunk_reassembler.h"

using namespace yymw::core;
using yymw::HistoryConfig;

namespace {

HistoryConfig makeCfg( std::uint32_t depth, std::size_t max_bytes,
                       std::uint32_t ttl_ms )
{
    HistoryConfig c;
    c.patterns.push_back( "t/**" );
    c.depth                = depth;
    c.max_bytes_per_topic  = max_bytes;
    c.ttl_ms               = ttl_ms;
    return c;
}

}  // namespace

TEST_CASE( "history store: depth eviction with metrics" )
{
    HistoryStore st( makeCfg( 3, 0, 0 ) );
    for ( std::uint64_t i = 1; i <= 5; ++i )
    {
        st.put( "t/a", "src1", i, 1000 + i, "x", 1 );
    }
    auto r = st.query( HistoryQuery{ "t/a", 0, 0, 0, 0, false, 0 } );
    REQUIRE( r.entries.size() == 3 );
    CHECK( r.entries.front().seq == 3 );
    CHECK( r.entries.back().seq == 5 );
    CHECK( st.evicted() == 2 );
    CHECK( st.evictedBytes() == 2 );
}

TEST_CASE( "history store: byte cap evicts oldest until under limit" )
{
    HistoryStore st( makeCfg( 0, 10, 0 ) );  // depth 不限，字节上限 10
    for ( std::uint64_t i = 1; i <= 4; ++i )
    {
        st.put( "t/b", "src1", i, 1000 + i, "abcd", 4 );  // 4B×4=16 > 10
    }
    auto r = st.query( HistoryQuery{ "t/b", 0, 0, 0, 0, false, 0 } );
    REQUIRE( r.entries.size() == 2 );
    CHECK( r.entries[ 0 ].seq == 3 );
    CHECK( r.entries[ 1 ].seq == 4 );
    CHECK( st.evicted() == 2 );
}

TEST_CASE( "history store: ttl evicts expired on put" )
{
    HistoryStore st( makeCfg( 0, 0, 100 ) );
    st.put( "t/c", "src1", 1, 1000, "a", 1 );
    st.put( "t/c", "src1", 2, 1150, "b", 1 );
    st.put( "t/c", "src1", 3, 1200, "c", 1 );  // 1200-1000>100 → seq1 过期；seq2(1150) 未过期
    auto r = st.query( HistoryQuery{ "t/c", 0, 0, 0, 0, false, 0 } );
    REQUIRE( r.entries.size() == 2 );
    CHECK( r.entries[ 0 ].seq == 2 );
    CHECK( st.evicted() == 1 );
}

TEST_CASE( "history store: oversized single entry rejected with counter" )
{
    HistoryStore st( makeCfg( 0, 4, 0 ) );
    st.put( "t/d", "src1", 1, 1000, "abcdef", 6 );  // 单帧 > 上限
    CHECK( st.rejected() == 1 );
    auto r = st.query( HistoryQuery{ "t/d", 0, 0, 0, 0, false, 0 } );
    CHECK( r.entries.empty() );
}

TEST_CASE( "history store: chunked fragments skipped, big frames excluded" )
{
    // 构造合法分块头（与大帧自动分块的 chunk 一致）：视频帧等大帧在发布端
    // 被切成多条 chunk，单条碎片无法独立回放，put 必须拦截并计数
    yymw::chunked::Header h {};
    h.magic       = yymw::chunked::kMagic;
    h.version     = yymw::chunked::kVersion;
    h.header_size = static_cast<std::uint16_t>( sizeof( yymw::chunked::Header ) );
    h.frame_id    = 1;
    h.chunk_count = 6;
    h.chunk_index = 0;
    h.total_size  = 8192;
    h.offset      = 0;
    h.payload_size = 1400;
    h.flags        = 0;
    std::string frag( sizeof( h ) + 1400, '\0' );
    std::memcpy( frag.data(), &h, sizeof( h ) );

    HistoryStore st( makeCfg( 0, 0, 0 ) );
    st.put( "t/chunk", "src1", 1, 1000, frag.data(), frag.size() );
    st.put( "t/chunk", "src1", 2, 1001, frag.data(), frag.size() );
    CHECK( st.chunkedSkipped() == 2 );
    CHECK( st.query( HistoryQuery{ "t/chunk", 0, 0, 0, 0, false, 0 } )
              .entries.empty() );
    CHECK( st.backlog( "t/chunk" ).empty() );

    // 未分块的整包消息不受影响，照常入库
    st.put( "t/chunk", "src1", 3, 1002, "plain", 5 );
    auto r = st.query( HistoryQuery{ "t/chunk", 0, 0, 0, 0, false, 0 } );
    REQUIRE( r.entries.size() == 1 );
    CHECK( r.entries[ 0 ].payload == "plain" );
    CHECK( st.chunkedSkipped() == 2 );
}

TEST_CASE( "history store: query filters (window/before_seq/limit/last)" )
{
    HistoryStore st( makeCfg( 10, 0, 0 ) );
    for ( std::uint64_t i = 1; i <= 6; ++i )
    {
        st.put( "t/e", "src1", i, 1000 + i, "v", 1 );
    }
    // 时间窗 [1002, 1004] → seq 2..4
    auto rw = st.query( HistoryQuery{ "t/e", 1002, 1004, 0, 0, false, 0 } );
    REQUIRE( rw.entries.size() == 3 );
    CHECK( rw.entries.front().seq == 2 );
    CHECK( rw.entries.back().seq == 4 );

    // before_seq=4 → seq 1..3（迟加入者先订阅后以首实时 seq 索历史，无重叠）
    auto rb = st.query( HistoryQuery{ "t/e", 0, 0, 4, 0, false, 0 } );
    REQUIRE( rb.entries.size() == 3 );
    CHECK( rb.entries.back().seq == 3 );

    // limit=2 → 取最新两条
    auto rl = st.query( HistoryQuery{ "t/e", 0, 0, 0, 2, false, 0 } );
    REQUIRE( rl.entries.size() == 2 );
    CHECK( rl.entries[ 0 ].seq == 5 );
    CHECK( rl.entries[ 1 ].seq == 6 );

    // last_only → 仅最新
    auto rt = st.query( HistoryQuery{ "t/e", 0, 0, 0, 0, true, 0 } );
    REQUIRE( rt.entries.size() == 1 );
    CHECK( rt.entries[ 0 ].seq == 6 );

    // max_bytes 截断：每条 1B×6，限 2B → 保留最新 2 条 + truncated
    auto rc = st.query( HistoryQuery{ "t/e", 0, 0, 0, 0, false, 2 } );
    REQUIRE( rc.entries.size() == 2 );
    CHECK( rc.truncated );
    CHECK( rc.entries.front().seq == 5 );

    // 空 topic
    auto rz = st.query( HistoryQuery{ "t/none", 0, 0, 0, 0, false, 0 } );
    CHECK( rz.entries.empty() );
}

TEST_CASE( "history store: entries keep original src_uuid and seq" )
{
    HistoryStore st( makeCfg( 0, 0, 0 ) );
    st.put( "t/f", "uuid-aaaa", 42, 1000, "frame", 5 );
    st.put( "t/f", "uuid-bbbb", 7, 1001, "frame", 5 );
    auto r = st.query( HistoryQuery{ "t/f", 0, 0, 0, 0, false, 0 } );
    REQUIRE( r.entries.size() == 2 );
    // 入队顺序保留（两 publisher 各自 seq 单调不干预），src 透传不改写
    CHECK( r.entries[ 0 ].src_uuid == "uuid-aaaa" );
    CHECK( r.entries[ 0 ].seq == 42 );
    CHECK( r.entries[ 1 ].src_uuid == "uuid-bbbb" );
    CHECK( r.entries[ 1 ].seq == 7 );
}

TEST_CASE( "history store: backlog overview" )
{
    HistoryStore st( makeCfg( 10, 0, 0 ) );
    st.put( "t/g", "s", 1, 1000, "ab", 2 );
    st.put( "t/g", "s", 2, 1010, "cd", 2 );
    st.put( "t/h", "s", 9, 2000, "e", 1 );
    auto all = st.backlog( "" );
    REQUIRE( all.size() == 2 );
    const auto& g = all[ 0 ].topic == "t/g" ? all[ 0 ] : all[ 1 ];
    CHECK( g.count == 2 );
    CHECK( g.bytes == 4 );
    CHECK( g.min_seq == 1 );
    CHECK( g.max_seq == 2 );
    CHECK( g.min_ts_ms == 1000 );
    CHECK( g.max_ts_ms == 1010 );
    auto one = st.backlog( "t/h" );
    REQUIRE( one.size() == 1 );
    CHECK( one[ 0 ].topic == "t/h" );
    CHECK( one[ 0 ].count == 1 );
}
