// inproc_typed_demo —— 同进程 Local 类型订阅 + 跨进程 Remote 类型订阅
//
//   运行方式：
//     终端 1：./inproc_typed_demo pub
//     终端 2：./inproc_typed_demo sub
//
//   无需任何 IP / 端口配置：registry.auto_connect=true（默认）+
//   无显式 listen_endpoint → pub 自动在 0.0.0.0:0 listen，
//   ctrl_port 写入同机注册表槽；sub 扫描注册表发现 pub 并自动直连其
//   ctrl_port，零配置自动发现 + 自动连接。
//
//   核心链路：TypedPublisher<Frame, TrivialCodec<Frame>> 发布时，
//   同进程 LocalBus 直收（零拷贝 shared_ptr 扇出），远端 peer 走
//   TrivialCodec 编码经 TCP 送达后 decode 汇入远端 LocalBus strand。

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include "yymw/middleware.h"
#include "yymw/typed_publisher.h"

using namespace std::chrono_literals;

struct Frame
{
    std::int64_t seq   = 0;
    double       value = 0.0;
    char         tag[32] {};

    Frame() = default;
    Frame( std::int64_t s, double v, const char* t )
        : seq( s ), value( v )
    {
        std::memset( tag, 0, sizeof( tag ) );
        if ( t )
        {
            std::strncpy( tag, t, sizeof( tag ) - 1 );
        }
    }
};

using Codec = yymw::TrivialCodec<Frame>;

static void print_usage( const char* prog )
{
    std::printf(
        "Usage: %s pub        # 发布端（自动 listen + 注册表通告）\n"
        "       %s sub        # 订阅端（零配置自动发现同机 pub）\n"
        "\n"
        "核心路径：registry.auto_connect=true（默认）+ 无显式 listen/connect\n"
        "endpoint → pub 自动在 0.0.0.0:0 listen 并将 ctrl_port 写入注册表槽，\n"
        "sub 扫描注册表发现 pub 并自动直连其 ctrl_port，无需任何 IP 配置。\n",
        prog,
        prog );
}

yymw::Config make_pub_config()
{
    yymw::Config c  = yymw::Config::createDefault();
    c.node_name     = "typed-pub";
    // registry.auto_connect=true + 不设 listen_endpoint →
    // 后端自动在 0.0.0.0:0 listen（内核分配）并写入注册表槽，
    // 同机 sub 通过注册表零配置自动发现并建连
    c.net.ipc_mode = "tcp";
    return c;
}

yymw::Config make_sub_config()
{
    yymw::Config c  = yymw::Config::createDefault();
    c.node_name     = "typed-sub";
    // registry.auto_connect=true + 不设 connect_endpoint →
    // 扫描同机注册表，发现 typed-pub 有匹配主题兴趣 → 自动直连其 ctrl_port
    c.net.ipc_mode = "tcp";
    return c;
}

// ======================================================================
// pub 端
// ======================================================================
int run_pub()
{
    auto cfg = make_pub_config();
    yymw::Middleware mw;
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[pub] Middleware init FAILED\n" );
        return 1;
    }
    std::printf( "[pub] middleware OK, backend=%s\n", mw.backendName() );

    // 同进程 Local 类型订阅
    std::atomic<int> local_got { 0 };
    auto sub_local = mw.subscribe<Frame>(
        "demo/typed/frame",
        [ &local_got ]( std::shared_ptr<const Frame> p )
        {
            local_got.fetch_add( 1, std::memory_order_relaxed );
            std::printf(
                "  [pub-LocalBus] seq=%lld value=%.3f tag=%s\n",
                static_cast<long long>( p->seq ),
                p->value,
                p->tag );
        } );
    if ( !static_cast<bool>( sub_local ) )
    {
        std::fprintf( stderr, "[pub] Local typed sub FAILED\n" );
        return 1;
    }
    std::printf( "[pub] Local typed sub registered\n" );

    // TypedPublisher（allow_byte=true，有远端 peer 时编码走后端）
    auto pub = mw.createTypedPublisher<Frame, Codec>( "demo/typed/frame" );
    if ( !pub )
    {
        std::fprintf( stderr, "[pub] TypedPublisher create FAILED\n" );
        return 1;
    }
    std::printf( "[pub] TypedPublisher ready, waiting for remote peer...\n" );

    // 等待远端 peer 连上（允许超时）
    auto t0 = std::chrono::steady_clock::now();
    while ( std::chrono::steady_clock::now() - t0 < 10s )
    {
        auto s = mw.stats();
        if ( s.peers_connected > 0 )
        {
            std::printf(
                "[pub] remote peer connected (peers=%lu), publishing...\n",
                static_cast<unsigned long>( s.peers_connected ) );
            break;
        }
        std::this_thread::sleep_for( 100ms );
    }
    if ( std::chrono::steady_clock::now() - t0 >= 10s )
    {
        std::printf(
            "[pub] timeout waiting for remote peer, publish anyway "
            "(Local-only)\n" );
    }

    const int N = 10;
    std::printf( "[pub] publishing %d frames...\n", N );
    for ( int i = 0; i < N; ++i )
    {
        Frame f( i, i * 3.14159, "from-pub" );
        auto ok = pub->publish( std::make_shared<const Frame>( f ) );
        if ( !ok )
        {
            std::fprintf( stderr, "[pub] publish FAILED at i=%d\n", i );
        }
        std::this_thread::sleep_for( 100ms );
    }

    // 等待 LocalBus 回调全部触发
    std::this_thread::sleep_for( 500ms );

    std::printf(
        "[pub] done. LocalBus received=%d, last_mode=%d, published=%lu\n",
        local_got.load(),
        static_cast<int>( pub->lastMode() ),
        static_cast<unsigned long>( pub->publishedCount() ) );

    sub_local.reset();
    pub->shutdown();
    mw.shutdown();
    return 0;
}

// ======================================================================
// sub 端
// ======================================================================
int run_sub()
{
    auto cfg = make_sub_config();
    yymw::Middleware mw;
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[sub] Middleware init FAILED\n" );
        return 1;
    }
    std::printf( "[sub] middleware OK, registry.auto_connect=true\n" );

    // 先注册 typed sub —— auto_connect 后台线程扫描注册表建立 TCP
    // 连接，可能等连接完 pub 已经发完了。必须先订阅再等连接，
    // 否则 pub 的 SUB 通告 + 数据帧到达时 sub 端没有订阅匹配。
    std::atomic<int> remote_got { 0 };
    Codec codec;
    auto sub_remote = mw.subscribe<Frame, Codec>(
        "demo/typed/frame",
        [ &remote_got ]( std::shared_ptr<const Frame> p )
        {
            remote_got.fetch_add( 1, std::memory_order_relaxed );
            std::printf(
                "  [sub-Remote]   seq=%lld value=%.3f tag=%s\n",
                static_cast<long long>( p->seq ),
                p->value,
                p->tag );
        },
        yymw::SourceMask::Remote,
        codec );
    if ( !static_cast<bool>( sub_remote ) )
    {
        std::fprintf( stderr,
                      "[sub] Remote typed sub FAILED (need codec.decode)\n" );
        return 1;
    }
    std::printf( "[sub] Remote typed sub registered\n" );

    // 等待 auto_connect 后台线程扫描注册表并建立 TCP 连接
    auto t0 = std::chrono::steady_clock::now();
    while ( std::chrono::steady_clock::now() - t0 < 5s )
    {
        auto s = mw.stats();
        if ( s.peers_connected > 0 )
        {
            std::printf(
                "[sub] auto-connected peer (peers=%lu), waiting for "
                "frames...\n",
                static_cast<unsigned long>( s.peers_connected ) );
            break;
        }
        std::this_thread::sleep_for( 50ms );
    }

    // 等待 pub 发完：最多 8s（pub 等 peer 10s + 发布 10*100ms + 500ms
    // drain）。收到 10 条即提前退出。
    t0 = std::chrono::steady_clock::now();
    while ( std::chrono::steady_clock::now() - t0 < 8s
            && remote_got.load() < 10 )
    {
        std::this_thread::sleep_for( 100ms );
    }

    std::printf( "[sub] done. Remote received=%d\n", remote_got.load() );

    sub_remote.reset();
    mw.shutdown();
    return 0;
}

int main( int argc, char* argv[] )
{
    if ( argc < 2 )
    {
        print_usage( argv[ 0 ] );
        return 1;
    }
    const std::string mode = argv[ 1 ];

    if ( mode == "pub" )
    {
        return run_pub();
    }
    if ( mode == "sub" )
    {
        return run_sub();
    }
    print_usage( argv[ 0 ] );
    return 1;
}
