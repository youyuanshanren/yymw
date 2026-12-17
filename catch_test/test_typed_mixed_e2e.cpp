// M1 e2e：同进程类型订阅 + 跨进程（TCP loopback）类型订阅，同一条 TypedPublisher
// 发布同时触发两边送达。
//   Part 1  Local-only 类型订阅（TypedSubscription，仅 SourceMask::Local）
//   Part 2  同进程 Local + 跨进程 Remote（SourceMask::All 组合）
//   Part 3  Remote-only typed sub（仅 SourceMask::Remote，只靠后端字节解码）
//   Part 4  LocalBus 统计 + 退订后 Local 不再收、Remote 仍可收到
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "backend/core/core_backend.h"
#include "yymw/middleware.h"
#include "yymw/typed_bus.h"
#include "yymw/typed_publisher.h"

using namespace std::chrono_literals;

namespace {

// --- 共享的 trivially copyable 消息结构 ---
struct TestFrame
{
    std::int64_t seq   = 0;
    double       value = 0.0;
    char         tag[16] {};

    TestFrame() = default;
    TestFrame( std::int64_t s, double v, const char* t )
        : seq( s ), value( v )
    {
        std::memset( tag, 0, sizeof( tag ) );
        if ( t )
        {
            std::strncpy( tag, t, sizeof( tag ) - 1 );
        }
    }
};

// --- 收集器：同进程 Local 侧（直接收到 shared_ptr<const T>）---
template <class T>
struct TypedCollector
{
    mutable std::mutex                                     m;
    std::condition_variable                               cv;
    std::vector<std::shared_ptr<const T>>                 got;
    std::vector<std::string>                              topics;

    void operator()( std::shared_ptr<const T> p )
    {
        std::lock_guard<std::mutex> lk( m );
        got.push_back( std::move( p ) );
        cv.notify_all();
    }

    void operator()( std::shared_ptr<const T> p, const std::string& tp )
    {
        std::lock_guard<std::mutex> lk( m );
        got.push_back( std::move( p ) );
        topics.push_back( tp );
        cv.notify_all();
    }

    bool wait_for( std::size_t n, int timeout_ms )
    {
        std::unique_lock<std::mutex> lk( m );
        return cv.wait_for(
            lk,
            std::chrono::milliseconds( timeout_ms ),
            [&] { return got.size() >= n; } );
    }

    std::size_t size() const
    {
        std::lock_guard<std::mutex> lk( m );
        return got.size();
    }
};

bool wait_until( const std::function<bool()>& pred, int timeout_ms )
{
    auto t0 = std::chrono::steady_clock::now();
    while ( std::chrono::steady_clock::now() - t0
            < std::chrono::milliseconds( timeout_ms ) )
    {
        if ( pred() )
        {
            return true;
        }
        std::this_thread::sleep_for( 10ms );
    }
    return pred();
}

yymw::Config make_cfg( const std::string& name )
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name              = name;
    c.net.ipc_mode           = "tcp";
    return c;
}

}  // namespace

// ======================================================================
// Part 1：Local-only typed sub（纯同进程验证，走 LocalBus，不编码不走网络）
// ======================================================================
TEST_CASE(
    "typed mixed e2e: Local-only typed pub/sub same-process exact delivery" )
{
    yymw::Config cfg = make_cfg( "local-only" );
    auto be = std::make_unique<yymw::CoreBackend>( cfg );
    yymw::Middleware mw( std::move( be ) );
    REQUIRE( mw.initialize( cfg ) );

    // Local-only 类型订阅（不指定 SourceMask 时默认 Local）
    TypedCollector<TestFrame> local_col;
    auto sub = mw.subscribe<TestFrame>(
        "demo/frame/#",
        [ &local_col ]( std::shared_ptr<const TestFrame> p,
                        const std::string& tp )
        { local_col( std::move( p ), tp ); } );
    REQUIRE( static_cast<bool>( sub ) );

    // 创建允许走后端的 TypedPublisher（但本用例没有远端 peer，不会编码）
    auto pub = mw.createTypedPublisher<TestFrame,
                                       yymw::TrivialCodec<TestFrame>>(
        "demo/frame/topic" );
    REQUIRE( pub != nullptr );

    const int N = 20;
    for ( int i = 0; i < N; ++i )
    {
        TestFrame f( i, i * 1.5, "local" );
        REQUIRE( pub->publish( std::make_shared<const TestFrame>( f ) ) );
    }
    REQUIRE( local_col.wait_for( static_cast<std::size_t>( N ), 2000 ) );

    {
        std::lock_guard<std::mutex> lk( local_col.m );
        REQUIRE( local_col.got.size() == static_cast<std::size_t>( N ) );
        for ( int i = 0; i < N; ++i )
        {
            const auto& f = local_col.got[ static_cast<std::size_t>( i ) ];
            CHECK( f->seq == i );
            CHECK( f->value == Approx( i * 1.5 ) );
            CHECK( std::string( f->tag ) == "local" );
        }
    }
    CHECK( pub->lastMode() == yymw::DeliveryMode::LocalShared );

    sub.reset();
    pub->shutdown();
    mw.shutdown();
}

// ======================================================================
// Part 2：同进程 Local + 跨进程 Remote（核心复合场景）
//
//   Middleware A：
//     - 监听 TCP loopback
//     - TypedPublisher<TestFrame, TrivialCodec> 发布
//     - 注册 SourceMask::Local typed sub → 同进程 LocalBus 直收
//   Middleware B：
//     - 连接 A
//     - 注册 SourceMask::Remote typed sub → 后端字节帧 decode 后汇入
//
// 验证：发布 N 条，A 的 Local 和 B 的 Remote 两边同时收到相同数量、
//      相同字段。
// ======================================================================
TEST_CASE(
    "typed mixed e2e: LocalBus local + cross-process Remote typed sub" )
{
    // ---- A：发布端（零配置自动 listen + 注册表通告）----
    yymw::Config ca = make_cfg( "node-A" );
    ca.registry.segment_name = "yymw-test-typed-mixed";
    auto beA           = std::make_unique<yymw::CoreBackend>( ca );
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );

    // A：同进程 Local 类型订阅
    TypedCollector<TestFrame> local_col;
    auto sub_local = A.subscribe<TestFrame>(
        "demo/mixed/#",
        [ &local_col ]( std::shared_ptr<const TestFrame> p )
        { local_col( std::move( p ) ); } );
    REQUIRE( static_cast<bool>( sub_local ) );

    // ---- B：订阅端（零配置扫描注册表自动发现 A 并直连）----
    yymw::Config cb = make_cfg( "node-B" );
    cb.registry.segment_name = "yymw-test-typed-mixed";
    auto beB            = std::make_unique<yymw::CoreBackend>( cb );
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    // B：SourceMask::Remote typed sub（先注册，内部 createRemoteSubscriber 会广播 SUB 帧到 A）
    using Codec = yymw::TrivialCodec<TestFrame>;
    TypedCollector<TestFrame> remote_col;
    Codec codec;
    auto sub_remote = B.subscribe<TestFrame, Codec>(
        "demo/mixed/#",
        [ &remote_col ]( std::shared_ptr<const TestFrame> p )
        { remote_col( std::move( p ) ); },
        yymw::SourceMask::Remote,
        codec );
    REQUIRE( static_cast<bool>( sub_remote ) );

    // ---- A 发布（先创建 pub，让 auto-discovery 扫描能匹配 topic）----
    auto pub = A.createTypedPublisher<TestFrame, Codec>( "demo/mixed/topic" );
    REQUIRE( pub != nullptr );

    // 等待零配置自动发现建连 + B 的 SUB 帧传播到 A
    REQUIRE( wait_until(
        [ & ] { return A.stats().peers_connected > 0; }, 5000 ) );
    REQUIRE( wait_until(
        [ & ] { return ra->hasRemoteSubscriber( "demo/mixed/topic" ); },
        5000 ) );

    REQUIRE( wait_until(
        [ & ] { return pub->localSubscriberCount() > 0; }, 1000 ) );

    const int N = 30;
    for ( int i = 0; i < N; ++i )
    {
        TestFrame f( i, i * 0.5, "hybrid" );
        REQUIRE( pub->publish( std::make_shared<const TestFrame>( f ) ) );
    }

    // ---- 两边都该收到 ----
    REQUIRE( local_col.wait_for( static_cast<std::size_t>( N ), 3000 ) );
    REQUIRE( remote_col.wait_for( static_cast<std::size_t>( N ), 3000 ) );

    // Local 侧精确验证
    {
        std::lock_guard<std::mutex> lk( local_col.m );
        REQUIRE( local_col.got.size() == static_cast<std::size_t>( N ) );
        for ( int i = 0; i < N; ++i )
        {
            const auto& f = local_col.got[ static_cast<std::size_t>( i ) ];
            CHECK( f->seq == i );
            CHECK( f->value == Approx( i * 0.5 ) );
            CHECK( std::string( f->tag ) == "hybrid" );
        }
    }
    // Remote 侧（B 端）精确验证
    {
        std::lock_guard<std::mutex> lk( remote_col.m );
        REQUIRE( remote_col.got.size() == static_cast<std::size_t>( N ) );
        for ( int i = 0; i < N; ++i )
        {
            const auto& f = remote_col.got[ static_cast<std::size_t>( i ) ];
            CHECK( f->seq == i );
            CHECK( f->value == Approx( i * 0.5 ) );
            CHECK( std::string( f->tag ) == "hybrid" );
        }
    }

    // DeliveryMode：本进程有 Local 订阅 + 有远端 peer → LocalShared
    CHECK( pub->lastMode() == yymw::DeliveryMode::LocalShared );

    // A 的 LocalBus 统计应该显示 delivered >= N
    auto stats = A.localBus()->stats();
    CHECK( stats.published >= static_cast<std::uint64_t>( N ) );
    CHECK( stats.delivered >= static_cast<std::uint64_t>( N ) );
    CHECK( stats.no_subscriber == 0 );
    CHECK( stats.dropped == 0 );

    sub_remote.reset();
    sub_local.reset();
    pub->shutdown();
    B.shutdown();
    A.shutdown();
}

// ======================================================================
// Part 3：同进程 SourceMask::All 组合（Local + Remote 同 strand 串行）
//
//   A 既是发布者，又在 A 上注册 SourceMask::All 的 typed sub。
//   A publish 时，Local 扇出 + 远端 peer 来的字节 decode 后汇入同一
//   订阅 strand。这里重点是验证 All 模式下不会重复投、也不漏投。
// ======================================================================
TEST_CASE(
    "typed mixed e2e: SourceMask::All local+remote merged strand" )
{
    yymw::Config ca = make_cfg( "all-A" );
    ca.registry.segment_name = "yymw-test-typed-mixed";
    auto beA           = std::make_unique<yymw::CoreBackend>( ca );
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );

    // B：只为了制造 remote peer（让 A 的 publish 走编码路径）
    yymw::Config cb = make_cfg( "all-B" );
    cb.registry.segment_name = "yymw-test-typed-mixed";
    auto beB            = std::make_unique<yymw::CoreBackend>( cb );
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    // B 注册字节订阅，内部会广播 SUB 帧到 A
    std::atomic<int> b_bytes { 0 };
    auto sub_byte = B.createSubscriber(
        "demo/all/#",
        [ &b_bytes ]( const yymw::Message& )
        { b_bytes.fetch_add( 1, std::memory_order_relaxed ); } );
    REQUIRE( sub_byte != nullptr );

    // A 上注册 SourceMask::All 类型订阅 + 发布端（先创建，让 auto-discovery 能匹配 topic）
    using Codec = yymw::TrivialCodec<TestFrame>;
    TypedCollector<TestFrame> all_col;
    Codec codec;
    auto sub_all = A.subscribe<TestFrame, Codec>(
        "demo/all/#",
        [ &all_col ]( std::shared_ptr<const TestFrame> p )
        { all_col( std::move( p ) ); },
        yymw::SourceMask::All,
        codec );
    REQUIRE( static_cast<bool>( sub_all ) );

    auto pub = A.createTypedPublisher<TestFrame, Codec>( "demo/all/topic" );
    REQUIRE( pub != nullptr );

    // 等待零配置自动发现建连 + B 的 SUB 帧传播到 A
    REQUIRE( wait_until(
        [ & ] { return A.stats().peers_connected > 0; }, 5000 ) );
    REQUIRE( wait_until(
        [ & ] { return ra->hasRemoteSubscriber( "demo/all/topic" ); },
        5000 ) );

    REQUIRE( wait_until(
        [ & ] { return pub->localSubscriberCount() > 0; }, 1000 ) );

    const int N = 15;
    for ( int i = 0; i < N; ++i )
    {
        TestFrame f( i, i * 2.0, "all" );
        REQUIRE( pub->publish( std::make_shared<const TestFrame>( f ) ) );
    }

    // All 模式下 Local + Remote 都汇入：期望精确 N 条（不重复、不遗漏）
    REQUIRE( all_col.wait_for( static_cast<std::size_t>( N ), 3000 ) );
    {
        std::lock_guard<std::mutex> lk( all_col.m );
        REQUIRE( all_col.got.size() == static_cast<std::size_t>( N ) );
        for ( int i = 0; i < N; ++i )
        {
            CHECK( all_col.got[ static_cast<std::size_t>( i ) ]->seq == i );
        }
    }

    // B 端字节订阅应收到 N 条（确认网络字节链路确实走了）
    REQUIRE( wait_until(
        [ & ] { return b_bytes.load() >= N; }, 3000 ) );
    CHECK( b_bytes.load() >= N );

    sub_byte->shutdown();
    sub_all.reset();
    pub->shutdown();
    B.shutdown();
    A.shutdown();
}

// ======================================================================
// Part 4：Remote-only typed sub（仅走后端字节，不创建 LocalBus 匹配条目）
// ======================================================================
TEST_CASE(
    "typed mixed e2e: Remote-only typed sub (SourceMask::Remote only)" )
{
    yymw::Config ca = make_cfg( "ro-A" );
    ca.registry.segment_name = "yymw-test-typed-mixed";
    auto beA           = std::make_unique<yymw::CoreBackend>( ca );
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );

    yymw::Config cb = make_cfg( "ro-B" );
    cb.registry.segment_name = "yymw-test-typed-mixed";
    auto beB            = std::make_unique<yymw::CoreBackend>( cb );
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    using Codec = yymw::TrivialCodec<TestFrame>;
    TypedCollector<TestFrame> remote_only_col;
    Codec codec;
    auto sub_ro = B.subscribe<TestFrame, Codec>(
        "demo/ro/#",
        [ &remote_only_col ]( std::shared_ptr<const TestFrame> p )
        { remote_only_col( std::move( p ) ); },
        yymw::SourceMask::Remote,
        codec );
    REQUIRE( static_cast<bool>( sub_ro ) );

    // A 创建发布端（先创建，让 auto-discovery 能匹配 topic）
    auto pub = A.createTypedPublisher<TestFrame, Codec>( "demo/ro/topic" );
    REQUIRE( pub != nullptr );

    // 等待零配置自动发现建连 + B 的 SUB 帧传播到 A
    REQUIRE( wait_until(
        [ & ] { return A.stats().peers_connected > 0; }, 5000 ) );
    REQUIRE( wait_until(
        [ & ] { return ra->hasRemoteSubscriber( "demo/ro/topic" ); },
        5000 ) );

    // A 的 LocalBus 上没有 Local 类型订阅 → subscriberCount 应为 0
    // （但 pub 内部可能缓存过一次，用 wait 确保传播）
    std::this_thread::sleep_for( 50ms );
    CHECK( pub->localSubscriberCount() == 0 );

    // 但远端有 peer → publish 应该编码走后端
    CHECK( pub->publish( std::make_shared<const TestFrame>( 100, 3.14, "ro" ) ) );
    REQUIRE( remote_only_col.wait_for( 1, 2000 ) );
    {
        std::lock_guard<std::mutex> lk( remote_only_col.m );
        REQUIRE( remote_only_col.got.size() == 1 );
        CHECK( remote_only_col.got.front()->seq == 100 );
        CHECK( remote_only_col.got.front()->value == Approx( 3.14 ) );
        CHECK( std::string( remote_only_col.got.front()->tag ) == "ro" );
    }
    // DeliveryMode 应为 RemoteOnly
    CHECK( pub->lastMode() == yymw::DeliveryMode::RemoteOnly );

    sub_ro.reset();
    pub->shutdown();
    B.shutdown();
    A.shutdown();
}

// ======================================================================
// Part 5：退订后 Local 不再收；Remote peer 仍可收到（验证退订隔离性）
// ======================================================================
TEST_CASE(
    "typed mixed e2e: unsubscribe Local leaves Remote sub unaffected" )
{
    yymw::Config ca = make_cfg( "ub-A" );
    ca.registry.segment_name = "yymw-test-typed-mixed";
    auto beA           = std::make_unique<yymw::CoreBackend>( ca );
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );

    yymw::Config cb = make_cfg( "ub-B" );
    cb.registry.segment_name = "yymw-test-typed-mixed";
    auto beB            = std::make_unique<yymw::CoreBackend>( cb );
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    using Codec = yymw::TrivialCodec<TestFrame>;

    // B 的远端 typed sub（先注册，内部会广播 SUB 帧到 A）
    TypedCollector<TestFrame> remote_col;
    Codec codec;
    auto sub_remote = B.subscribe<TestFrame, Codec>(
        "demo/ub/#",
        [ &remote_col ]( std::shared_ptr<const TestFrame> p )
        { remote_col( std::move( p ) ); },
        yymw::SourceMask::Remote,
        codec );
    REQUIRE( static_cast<bool>( sub_remote ) );

    // A 的本地 typed sub（Local-only）+ 发布端（先创建，让 auto-discovery 能匹配 topic）
    TypedCollector<TestFrame> local_col;
    auto sub_local = A.subscribe<TestFrame>(
        "demo/ub/#",
        [ &local_col ]( std::shared_ptr<const TestFrame> p )
        { local_col( std::move( p ) ); } );
    REQUIRE( static_cast<bool>( sub_local ) );

    auto pub = A.createTypedPublisher<TestFrame, Codec>( "demo/ub/topic" );
    REQUIRE( pub != nullptr );

    // 等待零配置自动发现建连 + B 的 SUB 帧传播到 A
    REQUIRE( wait_until(
        [ & ] { return A.stats().peers_connected > 0; }, 5000 ) );
    REQUIRE( wait_until(
        [ & ] { return ra->hasRemoteSubscriber( "demo/ub/topic" ); },
        5000 ) );

    // --- Phase 1：两边都收到 ---
    for ( int i = 0; i < 5; ++i )
    {
        TestFrame f( i, 0.0, "phase1" );
        pub->publish( std::make_shared<const TestFrame>( f ) );
    }
    REQUIRE( local_col.wait_for( 5, 2000 ) );
    REQUIRE( remote_col.wait_for( 5, 2000 ) );

    // --- Phase 2：退订 Local，remote 继续收 ---
    sub_local.reset();

    // 等待退订传播 + LocalBus 路由清理
    REQUIRE( wait_until(
        [ & ] { return pub->localSubscriberCount() == 0; }, 2000 ) );

    std::size_t local_before = local_col.size();
    for ( int i = 5; i < 10; ++i )
    {
        TestFrame f( i, 0.0, "phase2" );
        pub->publish( std::make_shared<const TestFrame>( f ) );
    }
    REQUIRE( remote_col.wait_for( 10, 3000 ) );
    // Local 侧不应再增长
    std::this_thread::sleep_for( 200ms );
    CHECK( local_col.size() == local_before );

    sub_remote.reset();
    pub->shutdown();
    B.shutdown();
    A.shutdown();
}
