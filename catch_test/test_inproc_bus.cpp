/// 进程内类型化消息总线单测（INPROC_TYPED_DESIGN）
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#include "catch.hpp"

#include "backend/core/core_backend.h"
#include "yymw/config_loader.h"
#include "yymw/frame_pool.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/shm_buffer.h"
#include "yymw/subscriber.h"
#include "yymw/typed_bus.h"
#include "yymw/typed_publisher.h"

using namespace std::chrono_literals;

namespace {

bool wait_until( const std::function<bool()>& pred, int timeout_ms )
{
    const auto t0 = std::chrono::steady_clock::now();
    while ( std::chrono::steady_clock::now() - t0
            < std::chrono::milliseconds( timeout_ms ) )
    {
        if ( pred() )
        {
            return true;
        }
        std::this_thread::sleep_for( 5ms );
    }
    return pred();
}

struct Item
{
    std::int32_t v = 0;
    std::int64_t seq = 0;
};

struct BigFrame
{
    std::uint32_t magic = 0;
    std::uint32_t bytes = 0;
    yymw::ShmBuffer payload;
};

struct BigFrameCodec
{
    static constexpr bool kShmCapable = true;

    std::size_t shmSize( const BigFrame& f ) const
    {
        return sizeof( std::uint32_t ) * 2 + f.bytes;
    }

    bool encodeShm( const BigFrame& f, void* dst, std::size_t size ) const
    {
        if ( dst == nullptr || size < shmSize( f ) || f.payload.size() < f.bytes )
        {
            return false;
        }
        auto* p = static_cast<std::uint8_t*>( dst );
        std::memcpy( p, &f.magic, sizeof( f.magic ) );
        std::memcpy( p + sizeof( f.magic ), &f.bytes, sizeof( f.bytes ) );
        if ( f.bytes > 0 )
        {
            std::memcpy( p + 8, f.payload.data(), f.bytes );
        }
        return true;
    }

    bool encode( const BigFrame& f, std::vector<std::uint8_t>& out ) const
    {
        out.resize( shmSize( f ) );
        return encodeShm( f, out.data(), out.size() );
    }

    bool decode( const yymw::Message& m, BigFrame& out ) const
    {
        if ( !m.data() || m.size() < 8 )
        {
            return false;
        }
        const auto* p = static_cast<const std::uint8_t*>( m.data() );
        std::memcpy( &out.magic, p, sizeof( out.magic ) );
        std::memcpy( &out.bytes, p + 4, sizeof( out.bytes ) );
        if ( m.size() < 8 + out.bytes )
        {
            return false;
        }
        if ( m.isShm() )
        {
            out.payload = yymw::shmBufferView( m, 8, out.bytes );
        }
        else
        {
            out.payload = yymw::detail::ShmBufferAccess::makeHeap( out.bytes );
            if ( out.bytes > 0 )
            {
                std::memcpy( out.payload.data(), p + 8, out.bytes );
            }
        }
        return out.payload.valid() || out.bytes == 0;
    }
};

struct Counter
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<Item> items;
    std::vector<std::string> topics;

    void onItem( std::shared_ptr<const Item> p )
    {
        {
            std::lock_guard<std::mutex> lk( m );
            items.push_back( *p );
        }
        cv.notify_all();
    }

    bool wait_for( std::size_t n, int timeout_ms )
    {
        std::unique_lock<std::mutex> lk( m );
        return cv.wait_for( lk,
                            std::chrono::milliseconds( timeout_ms ),
                            [ & ]
                            { return items.size() >= n; } );
    }
};

}  // namespace

// ----------------------------------------------------------------------
// LocalBus 基础
// ----------------------------------------------------------------------
TEST_CASE( "inproc config: inproc section parsed with defaults" )
{
    const std::string path =
        "/tmp/yymw_inproc_cfg_" + std::to_string( ::getpid() ) + ".json";
    {
        std::ofstream f( path );
        f << R"JSON5(
{
  "inproc": {
    "enabled": false,
    "workers": 3,
    "queue_capacity": 64,
    "overflow": "drop_newest",
    "pool_capacity": 8,
    "enable_frame_pool": false
  }
}
)JSON5";
    }
    yymw::Config cfg = yymw::Config::createDefault();
    std::string err;
    REQUIRE( yymw::loadConfigFile( path, cfg, &err ) );
    CHECK( !cfg.inproc.enabled );
    CHECK( cfg.inproc.workers == 3 );
    CHECK( cfg.inproc.queue_capacity == 64 );
    CHECK( cfg.inproc.overflow == "drop_newest" );
    CHECK( cfg.inproc.pool_capacity == 8 );
    CHECK( !cfg.inproc.enable_frame_pool );
    std::remove( path.c_str() );

    // 旧配置缺省：默认值可用
    yymw::Config def = yymw::Config::createDefault();
    CHECK( def.inproc.enabled );
    CHECK( def.inproc.workers == 1 );
    CHECK( def.inproc.queue_capacity == 1024 );
    CHECK( def.inproc.overflow == "drop_oldest" );
    CHECK( def.inproc.enable_frame_pool );
}

TEST_CASE( "inproc bus: shared_ptr fanout, wildcard, mismatch, topic" )
{
    yymw::LocalBus bus;
    std::vector<std::string> topics;
    std::vector<const Item*> addrs;
    std::vector<int> v1;
    std::vector<int> v2;
    std::mutex vm;

    auto sub1 = bus.subscribe<Item>(
        "algo/*/det",
        [ & ]( std::shared_ptr<const Item> p )
        {
            std::lock_guard<std::mutex> lk( vm );
            v1.push_back( p->v );
            addrs.push_back( p.get() );
        } );
    auto sub2 = bus.subscribe<Item>(
        "algo/**",
        [ & ]( std::shared_ptr<const Item> p )
        {
            std::lock_guard<std::mutex> lk( vm );
            v2.push_back( p->v );
        } );
    auto sub3 = bus.subscribe<Item>(
        "algo/#",
        [ & ]( std::shared_ptr<const Item> p, const std::string& topic )
        {
            std::lock_guard<std::mutex> lk( vm );
            topics.push_back( topic );
            (void)p;
        } );
    REQUIRE( static_cast<bool>( sub1 ) );
    REQUIRE( static_cast<bool>( sub2 ) );
    REQUIRE( static_cast<bool>( sub3 ) );

    // 类型不匹配：同 topic 发布另一种类型不触发本条订阅
    auto bad = bus.subscribe<int>( "algo/x/det", []( std::shared_ptr<const int> ) {} );
    REQUIRE( static_cast<bool>( bad ) );

    auto data = std::make_shared<Item>();
    data->v   = 7;
    bus.publish<Item>( "algo/x/det", data );
    REQUIRE( wait_until(
        [ & ]
        {
            std::lock_guard<std::mutex> lk( vm );
            return v1.size() == 1 && v2.size() == 1 && topics.size() == 1;
        },
        1000 ) );
    {
        std::lock_guard<std::mutex> lk( vm );
        CHECK( v1[ 0 ] == 7 );
        CHECK( v2[ 0 ] == 7 );
        CHECK( topics[ 0 ] == "algo/x/det" );
        CHECK( addrs[ 0 ] == data.get() );
    }
    CHECK( bad.mismatchCount() == 1 );
    CHECK( bus.stats().type_mismatch == 1 );

    // 非匹配 topic 不投递
    bus.publish<Item>( "other/x", std::make_shared<Item>() );
    CHECK( wait_until( [ & ] { return bus.stats().no_subscriber >= 1; }, 1000 ) );

    sub1.reset();
    sub2.reset();
    sub3.reset();
    bad.reset();
    CHECK( bus.subscriberCount( "algo/x/det" ) == 0 );
}

TEST_CASE( "inproc bus: fifo per subscription and reentrant publish" )
{
    yymw::LocalBus bus( [] {
        yymw::InprocConfig c;
        c.workers        = 2;
        c.queue_capacity = 64;
        return c;
    }() );

    std::mutex m;
    std::vector<int> got;
    std::atomic<int> reentered { 0 };
    auto subA = bus.subscribe<Item>(
        "a",
        [ & ]( std::shared_ptr<const Item> p )
        {
            {
                std::lock_guard<std::mutex> lk( m );
                got.push_back( p->v );
            }
            // 回调内重入发布到另一 topic
            if ( p->v == 1 )
            {
                auto child = std::make_shared<Item>();
                child->v  = 100;
                bus.publish<Item>( "b", child );
            }
        } );
    auto subB = bus.subscribe<Item>(
        "b",
        [ & ]( std::shared_ptr<const Item> ) { ++reentered; } );
    REQUIRE( static_cast<bool>( subA ) );
    REQUIRE( static_cast<bool>( subB ) );

    for ( int i = 1; i <= 50; ++i )
    {
        auto p = std::make_shared<Item>();
        p->v   = i;
        bus.publish<Item>( "a", p );
    }
    CHECK( wait_until( [ & ] { return reentered.load() == 1; }, 1000 ) );
    CHECK( wait_until(
        [ & ]
        {
            std::lock_guard<std::mutex> lk( m );
            return got.size() == 50;
        },
        2000 ) );
    {
        std::lock_guard<std::mutex> lk( m );
        REQUIRE( got.size() == 50 );
        for ( int i = 0; i < 50; ++i )
        {
            CHECK( got[ static_cast<std::size_t>( i ) ] == i + 1 );
        }
    }
}

TEST_CASE( "inproc bus: queue overflow policies and callback exception" )
{
    {
        yymw::InprocConfig c;
        c.workers        = 1;
        c.queue_capacity = 2;
        c.overflow       = "drop_oldest";
        yymw::LocalBus bus( c );
        std::mutex m;
        std::condition_variable gate_cv;
        bool gate_open = false;
        bool entered   = false;
        std::vector<int> got;
        auto sub = bus.subscribe<Item>(
            "t",
            [ & ]( std::shared_ptr<const Item> p )
            {
                {
                    std::unique_lock<std::mutex> lk( m );
                    if ( p->v == 1 )
                    {
                        entered = true;
                        gate_cv.notify_all();
                        gate_cv.wait( lk, [ & ] { return gate_open; } );
                    }
                    got.push_back( p->v );
                }
            } );
        REQUIRE( static_cast<bool>( sub ) );
        {
            auto p = std::make_shared<Item>();
            p->v   = 1;
            bus.publish<Item>( "t", p );
        }
        {
            std::unique_lock<std::mutex> lk( m );
            REQUIRE( gate_cv.wait_for( lk,
                                       std::chrono::milliseconds( 1000 ),
                                       [ & ] { return entered; } ) );
        }
        for ( int i = 2; i <= 5; ++i )
        {
            auto p = std::make_shared<Item>();
            p->v   = i;
            bus.publish<Item>( "t", p );
        }
        {
            std::lock_guard<std::mutex> lk( m );
            gate_open = true;
        }
        gate_cv.notify_all();
        CHECK( wait_until(
            [ & ]
            {
                std::lock_guard<std::mutex> lk( m );
                return got.size() >= 3;
            },
            1000 ) );
        {
            std::lock_guard<std::mutex> lk( m );
            REQUIRE( got.size() == 3 );
            CHECK( got[ 0 ] == 1 );
            CHECK( got[ 1 ] == 4 );
            CHECK( got[ 2 ] == 5 );
        }
        CHECK( bus.stats().dropped == 2 );
    }
    {
        yymw::InprocConfig c;
        c.workers        = 1;
        c.queue_capacity = 2;
        c.overflow       = "drop_newest";
        yymw::LocalBus bus( c );
        std::mutex m;
        std::condition_variable gate_cv;
        bool gate_open = false;
        bool entered   = false;
        std::vector<int> got;
        auto sub = bus.subscribe<Item>(
            "t",
            [ & ]( std::shared_ptr<const Item> p )
            {
                {
                    std::unique_lock<std::mutex> lk( m );
                    if ( p->v == 1 )
                    {
                        entered = true;
                        gate_cv.notify_all();
                        gate_cv.wait( lk, [ & ] { return gate_open; } );
                    }
                    got.push_back( p->v );
                }
            } );
        REQUIRE( static_cast<bool>( sub ) );
        {
            auto p = std::make_shared<Item>();
            p->v   = 1;
            bus.publish<Item>( "t", p );
        }
        {
            std::unique_lock<std::mutex> lk( m );
            REQUIRE( gate_cv.wait_for( lk,
                                       std::chrono::milliseconds( 1000 ),
                                       [ & ] { return entered; } ) );
        }
        for ( int i = 2; i <= 5; ++i )
        {
            auto p = std::make_shared<Item>();
            p->v   = i;
            bus.publish<Item>( "t", p );
        }
        {
            std::lock_guard<std::mutex> lk( m );
            gate_open = true;
        }
        gate_cv.notify_all();
        CHECK( wait_until(
            [ & ]
            {
                std::lock_guard<std::mutex> lk( m );
                return got.size() >= 3;
            },
            1000 ) );
        {
            std::lock_guard<std::mutex> lk( m );
            REQUIRE( got.size() == 3 );
            CHECK( got[ 0 ] == 1 );
            CHECK( got[ 1 ] == 2 );
            CHECK( got[ 2 ] == 3 );
        }
        CHECK( bus.stats().dropped == 2 );
    }
    {
        yymw::LocalBus bus;
        auto sub = bus.subscribe<Item>(
            "t",
            []( std::shared_ptr<const Item> )
            { throw std::runtime_error( "boom" ); } );
        auto p = std::make_shared<Item>();
        bus.publish<Item>( "t", p );
        CHECK( wait_until(
            [ & ] { return bus.stats().callback_errors == 1; }, 1000 ) );
    }
}

TEST_CASE( "inproc bus: subscription handle outlives bus and frame pool" )
{
    yymw::TypedSubscription<Item> sub;
    {
        yymw::InprocConfig c;
        c.queue_capacity = 4;  // pool_capacity 自动取 1
        c.workers        = 1;
        auto bus         = std::make_unique<yymw::LocalBus>( c );
        sub = bus->subscribe<Item>( "t",
                                    []( std::shared_ptr<const Item> ) {} );
        REQUIRE( static_cast<bool>( sub ) );

        auto p1 = bus->acquire<Item>();
        auto p2 = bus->acquire<Item>();
        REQUIRE( p1 != nullptr );
        REQUIRE( p2 != nullptr );
        CHECK( p1.get() != p2.get() );
        auto st = bus->poolStats<Item>();
        CHECK( st.capacity == 1 );
        CHECK( st.slots == 1 );
        CHECK( st.fallback == 1 );
        CHECK( bus->stats().pool_acquire == 2 );
        p1.reset();
        auto p3 = bus->acquire<Item>();
        CHECK( p3.get() != p2.get() );
        CHECK( bus->poolStats<Item>().inUse == 1 );
        p2.reset();
        p3.reset();
        const auto after = bus->poolStats<Item>();
        CHECK( after.recycled == 2 );
        bus->close();
        CHECK( bus->isClosed() );
        bus.reset();
    }
    // 句柄晚于总线析构：reset 安全
    sub.reset();
    CHECK( !sub );

    {
        yymw::InprocConfig c;
        c.enable_frame_pool = false;
        yymw::LocalBus bus( c );
        auto p = bus.acquire<Item>();
        REQUIRE( p != nullptr );
        CHECK( bus.poolStats<Item>().slots == 0 );
    }
}

// ----------------------------------------------------------------------
// Middleware 集成
// ----------------------------------------------------------------------
TEST_CASE( "inproc middleware: local typed pub/sub zero encode" )
{
    yymw::Middleware mw;
    auto bus = mw.localBus();
    REQUIRE( bus != nullptr );

    std::mutex m;
    const Item* a1 = nullptr;
    const Item* a2 = nullptr;
    std::string got_topic;
    std::atomic<int> count1 { 0 };
    std::atomic<int> count2 { 0 };
    auto sub1 = mw.subscribe<Item>(
        "algo/det",
        [ & ]( std::shared_ptr<const Item> p )
        {
            std::lock_guard<std::mutex> lk( m );
            a1 = p.get();
            ++count1;
        } );
    auto sub2 = mw.subscribe<Item>(
        "algo/*",
        [ & ]( std::shared_ptr<const Item> p, const std::string& topic )
        {
            std::lock_guard<std::mutex> lk( m );
            a2 = p.get();
            got_topic = topic;
            ++count2;
        } );
    REQUIRE( static_cast<bool>( sub1 ) );
    REQUIRE( static_cast<bool>( sub2 ) );

    auto pub = mw.createLocalPublisher<Item>( "algo/det" );
    REQUIRE( pub != nullptr );
    // 默认 Codec（NoCodec<T>）构造也应可编译使用（网络未初始化时仅本地路径）
    auto no_codec_pub = mw.createTypedPublisher<Item>( "algo/det" );
    REQUIRE( no_codec_pub != nullptr );
    auto p = pub->acquire();
    p->v   = 42;
    CHECK( pub->publish( std::move( p ) ) );
    CHECK( wait_until( [ & ] { return count1.load() == 1 && count2.load() == 1; }, 1000 ) );
    {
        std::lock_guard<std::mutex> lk( m );
        CHECK( a1 != nullptr );
        CHECK( a1 == a2 );
        CHECK( a1->v == 42 );
        CHECK( got_topic == "algo/det" );
    }
    CHECK( pub->encodedCount() == 0 );
    CHECK( pub->localSubscriberCount() == 2 );
    CHECK( pub->lastMode() == yymw::DeliveryMode::LocalShared );

    // 按值发布 + emplace
    Item v;
    v.v = 43;
    CHECK( pub->publish( v ) );
    CHECK( pub->emplace( 44 ) );
    CHECK( wait_until( [ & ] { return count1.load() == 3; }, 1000 ) );
    CHECK( pub->encodedCount() == 0 );

    // inproc 关闭：类型化入口不可用，但 LocalBus 仍可独立运行
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.inproc.enabled = false;
    cfg.registry.auto_connect = false;
    cfg.discovery.enabled = false;
    yymw::Middleware mw2;
    CHECK( mw2.initialize( cfg ) );
    CHECK( mw2.localBus() == nullptr );
    CHECK( mw2.createLocalPublisher<Item>( "x" ) == nullptr );
    auto empty_sub = mw2.subscribe<Item>( "x",
                                          []( std::shared_ptr<const Item> ) {} );
    CHECK( !empty_sub );
    mw2.shutdown();
}

TEST_CASE( "inproc middleware: typed + byte subscribers coexist, encode once" )
{
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.registry.auto_connect = false;
    cfg.discovery.enabled     = false;
    cfg.node_name             = "inproc-byte-node";
    cfg.shm.mode              = yymw::ShmMode::Disabled;

    auto be = std::make_unique<yymw::CoreBackend>( cfg );
    yymw::Middleware mw( std::move( be ) );
    REQUIRE( mw.initialize( cfg ) );

    std::mutex bm;
    std::vector<Item> byte_got;
    std::atomic<bool> byte_size_ok { true }; // 回调内不用 REQUIRE（Catch2 非线程安全）
    auto byteSub = mw.createSubscriber(
        "inproc/t",
        [ & ]( const yymw::Message& msg )
        {
            if ( msg.size() != sizeof( Item ) )
                byte_size_ok = false;
            Item it {};
            std::memcpy( &it, msg.data(), sizeof( it ) );
            std::lock_guard<std::mutex> lk( bm );
            byte_got.push_back( it );
        } );
    REQUIRE( byteSub != nullptr );

    std::atomic<int> typed1 { 0 };
    std::atomic<int> typed2 { 0 };
    // 持有 shared_ptr 而非裸指针：帧池语义为"最后一个引用归零即回收槽位并
    // 复用"（frame_pool.h release()），裸指针在回调返回后可能已指向被复用
    // 的槽位（曾导致 ref1->v 读到垃圾值的 flaky UAF）。持有引用既保活对象，
    // 又不影响 ref1 == ref2 的"共享同一对象"断言语义。
    std::shared_ptr<const Item> ref1;
    std::shared_ptr<const Item> ref2;
    std::mutex tm;
    auto tSub1 = mw.subscribe<Item>(
        "inproc/t",
        [ & ]( std::shared_ptr<const Item> p )
        {
            std::lock_guard<std::mutex> lk( tm );
            ref1 = std::move( p );
            ++typed1;
        } );
    auto tSub2 = mw.subscribe<Item>(
        "inproc/t",
        [ & ]( std::shared_ptr<const Item> p )
        {
            std::lock_guard<std::mutex> lk( tm );
            ref2 = std::move( p );
            ++typed2;
        } );
    REQUIRE( static_cast<bool>( tSub1 ) );
    REQUIRE( static_cast<bool>( tSub2 ) );

    auto pub = mw.createTypedPublisher<Item, yymw::TrivialCodec<Item>>(
        "inproc/t" );
    REQUIRE( pub != nullptr );
    const int N = 3;
    for ( int i = 1; i <= N; ++i )
    {
        auto p = std::make_shared<Item>();
        p->v   = i;
        CHECK( pub->publish( p ) );
    }
    CHECK( wait_until(
        [ & ]
        {
            std::lock_guard<std::mutex> lk( bm );
            return byte_got.size() >= static_cast<std::size_t>( N );
        },
        2000 ) );
    CHECK( wait_until(
        [ & ] { return typed1.load() == N && typed2.load() == N; }, 2000 ) );
    {
        std::lock_guard<std::mutex> lk( tm );
        CHECK( ref1 != nullptr );
        CHECK( ref1 == ref2 );
        CHECK( ref1->v == N );
    }
    {
        std::lock_guard<std::mutex> lk( bm );
        REQUIRE( byte_got.size() >= static_cast<std::size_t>( N ) );
        for ( int i = 0; i < N; ++i )
        {
            CHECK( byte_got[ static_cast<std::size_t>( i ) ].v == i + 1 );
        }
    }
    CHECK( byte_size_ok.load() ); // 主线程断言回调内收集的大小标志
    CHECK( pub->encodedCount() == static_cast<std::uint64_t>( N ) );
    CHECK( pub->localSubscriberCount() == 2 );
    CHECK( pub->lastMode() == yymw::DeliveryMode::LocalShared );

    tSub1.reset();
    tSub2.reset();
    byteSub->shutdown();
    mw.shutdown();
}

TEST_CASE( "inproc middleware: remote typed subscription decodes tcp bytes" )
{
    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-inproc-rem";
    ca.node_name             = "inproc-rem-A";
    ca.net.ipc_mode          = "tcp";
    ca.shm.mode              = yymw::ShmMode::Disabled;
    auto beA = std::make_unique<yymw::CoreBackend>( ca );
    auto* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-inproc-rem";
    cb.node_name             = "inproc-rem-B";
    cb.net.ipc_mode          = "tcp";
    cb.shm.mode              = yymw::ShmMode::Disabled;
    auto beB = std::make_unique<yymw::CoreBackend>( cb );
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    std::mutex m;
    std::vector<Item> got;
    auto remoteSub = B.subscribe<Item>(
        "remote/t",
        [ & ]( std::shared_ptr<const Item> p )
        {
            std::lock_guard<std::mutex> lk( m );
            got.push_back( *p );
        },
        yymw::SourceMask::Remote,
        yymw::TrivialCodec<Item> {} );
    REQUIRE( static_cast<bool>( remoteSub ) );

    // A 创建发布端（先创建，让 auto-discovery 能匹配 topic）
    auto pub = A.createTypedPublisher<Item, yymw::TrivialCodec<Item>>(
        "remote/t" );
    REQUIRE( pub != nullptr );

    // 等待零配置自动发现建连 + SUB 帧传播
    CHECK( wait_until( [ & ] { return A.stats().peers_connected > 0; }, 5000 ) );
    CHECK( wait_until( [ & ] { return ra->hasRemoteSubscriber( "remote/t" ); },
                       5000 ) );

    std::atomic<int> localGot { 0 };
    auto localSub = A.subscribe<Item>(
        "remote/t",
        [ & ]( std::shared_ptr<const Item> ) { ++localGot; } );

    Item v;
    v.v = 99;
    bool sent = false;
    CHECK( wait_until(
        [ & ]
        {
            sent = pub->publish( v );
            return sent && pub->encodedCount() > 0;
        },
        2000 ) );
    CHECK( wait_until(
        [ & ]
        {
            std::lock_guard<std::mutex> lk( m );
            return !got.empty();
        },
        3000 ) );
    {
        std::lock_guard<std::mutex> lk( m );
        REQUIRE( !got.empty() );
        CHECK( got.back().v == 99 );
    }
    CHECK( wait_until( [ & ] { return localGot.load() > 0; }, 2000 ) );
    CHECK( pub->lastMode() == yymw::DeliveryMode::LocalShared );

    localSub.reset();
    remoteSub.reset();
    A.shutdown();
    B.shutdown();
}

TEST_CASE( "inproc middleware: shm fanout shares one shm payload with local view" )
{
    auto setup_shm = []( yymw::Config& c )
    {
        c.shm.mode                  = yymw::ShmMode::External;
        c.shm.alloc_mode            = yymw::ShmAllocMode::Pooled;
        c.shm.threshold             = 4096;
        c.shm.pool_slot_size        = 64 * 1024;
        c.shm.pool_slot_count       = 4;
        c.shm.pool_wait_ms          = 3000;
        c.shm.pool_retire_grace_ms  = 150;
        c.shm.name_prefix           = "yymw-inproc-fanout";
    };

    yymw::Config ca = yymw::Config::createDefault();
    ca.registry.segment_name = "yymw-test-inproc-shm";
    ca.node_name             = "inproc-shm-A";
    setup_shm( ca );
    auto beA = std::make_unique<yymw::CoreBackend>( ca );
    auto* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );
    REQUIRE( ra->effectiveShmMode() == yymw::ShmMode::External );

    yymw::Config cb = yymw::Config::createDefault();
    cb.registry.segment_name = "yymw-test-inproc-shm";
    cb.node_name             = "inproc-shm-B";
    setup_shm( cb );
    auto beB = std::make_unique<yymw::CoreBackend>( cb );
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    std::mutex rbm;
    std::vector<std::uint32_t> remote_magics;
    std::vector<std::uint32_t> remote_sizes;
    std::atomic<int> remote_shm_count { 0 };
    auto remoteSub = B.subscribe<BigFrame>(
        "fanout/frame",
        [ & ]( std::shared_ptr<const BigFrame> p )
        {
            if ( p->payload.isShm() )
            {
                ++remote_shm_count;
            }
            std::lock_guard<std::mutex> lk( rbm );
            remote_magics.push_back( p->magic );
            remote_sizes.push_back( static_cast<std::uint32_t>(
                p->payload.size() ) );
        },
        yymw::SourceMask::Remote,
        BigFrameCodec {} );
    REQUIRE( static_cast<bool>( remoteSub ) );

    // A 创建发布端（先创建，让 auto-discovery 能匹配 topic）
    auto pub = A.createTypedPublisher<BigFrame, BigFrameCodec>(
        "fanout/frame" );
    REQUIRE( pub != nullptr );

    // 等待零配置自动发现建连 + SUB 帧传播
    CHECK( wait_until( [ & ] { return A.stats().peers_connected > 0; }, 5000 ) );
    CHECK( wait_until(
        [ & ] { return ra->hasRemoteSubscriber( "fanout/frame" ); }, 5000 ) );

    std::mutex lm;
    std::vector<std::uint32_t> local_magics;
    std::atomic<int> local_shm_view { 0 };
    std::atomic<int> local_payload_bytes { 0 };
    auto localSub = A.subscribe<BigFrame>(
        "fanout/frame",
        [ & ]( std::shared_ptr<const BigFrame> p )
        {
            if ( p->payload.isShm() )
            {
                ++local_shm_view;
            }
            local_payload_bytes.store( static_cast<int>( p->payload.size() ) );
            std::lock_guard<std::mutex> lk( lm );
            local_magics.push_back( p->magic );
        } );
    REQUIRE( static_cast<bool>( localSub ) );

    const std::uint32_t payload_bytes = 8192;
    auto frame     = pub->acquire();
    frame->magic   = 0x12345678u;
    frame->bytes   = payload_bytes;
    frame->payload = yymw::detail::ShmBufferAccess::makeHeap( payload_bytes );
    std::memset( frame->payload.data(), 0x5A, payload_bytes );
    CHECK( pub->publish( std::shared_ptr<const BigFrame>( std::move( frame ) ) ) );

    CHECK( wait_until(
        [ & ]
        {
            std::lock_guard<std::mutex> lk( lm );
            return !local_magics.empty();
        },
        2000 ) );
    CHECK( wait_until(
        [ & ]
        {
            std::lock_guard<std::mutex> lk( rbm );
            return !remote_magics.empty();
        },
        3000 ) );

    CHECK( pub->lastMode() == yymw::DeliveryMode::ShmFanout );
    CHECK( pub->encodedCount() == 1 );
    CHECK( local_shm_view.load() == 1 );
    CHECK( local_payload_bytes.load() == static_cast<int>( payload_bytes ) );
    {
        std::lock_guard<std::mutex> lk( rbm );
        REQUIRE( !remote_magics.empty() );
        CHECK( remote_magics.back() == 0x12345678u );
        CHECK( remote_sizes.back() == payload_bytes );
    }
    CHECK( remote_shm_count.load() >= 1 );

    localSub.reset();
    remoteSub.reset();
    A.shutdown();
    B.shutdown();
}
