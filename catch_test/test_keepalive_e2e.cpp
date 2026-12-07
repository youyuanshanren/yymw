// 心跳判死 e2e（DESIGN LINK_MONITOR §4.3 路径 B / §4.4）：
//   子进程 = 对端节点 A（监听临时端口），连接建立后 raise(SIGSTOP) 冻结——
//   socket 保持打开、不发 FIN（模拟"网线拔出/对端整机静默"，而非进程退出）；
//   本进程 = 节点 B（订阅端 + set_peer_event_callback），按 peer_timeout_ms
//   判死。断言：
//     - Up 事件正常上报；
//     - Down 事件 reason == "keepalive_timeout"、error == TransportHeartbeatTimeout
//       （秒级，而非内核重传的分钟级）。
// 辅助断言：pal::set_tcp_keepalive 在本平台可用（路径 A）。
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "backend/core/core_backend.h"
#include "pal/pal_socket.h"
#include "yymw/middleware.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

namespace {
// 快速心跳参数：200ms 发一拍，600ms 静默判死（秒级检测）
void apply_fast_heartbeat( yymw::Config& c )
{
    c.registry.enabled    = false;
    c.registry.auto_connect = false;
    c.net.ipc_mode        = "tcp";  // 纯 TCP 路径，排除 UDS 变量
    c.net.keepalive_ms    = 200;
    c.net.peer_timeout_ms = 600;
}
}  // namespace

TEST_CASE( "keepalive e2e: tcp keepalive option supported" )
{
    // 路径 A：内核 keepalive 选项在本平台可用（Linux/Android/QNX）
    std::uint16_t port = 0;
    int lfd = yymw::pal::tcp_listen( "127.0.0.1", 0, &port );
    REQUIRE( lfd >= 0 );
    int cfd = yymw::pal::tcp_connect( "127.0.0.1", port, 1000 );
    REQUIRE( cfd >= 0 );
    CHECK( yymw::pal::set_tcp_keepalive( cfd, 1, 1, 5 ) );
    yymw::pal::close_fd( cfd );
    yymw::pal::close_fd( lfd );
}

TEST_CASE( "keepalive e2e: silent peer dropped with heartbeat timeout" )
{
    // 未启动任何线程前 fork：子进程跑对端 A，本进程跑观察端 B
    int port_pipe[ 2 ];
    REQUIRE( ::pipe( port_pipe ) == 0 );
    pid_t child = ::fork();
    REQUIRE( child >= 0 );
    if ( child == 0 )
    {
        ::close( port_pipe[ 0 ] );
        // ---- 子进程：节点 A（监听方）----
        yymw::Config ca = yymw::Config::create_default();
        ca.node_name = "ka-node-A";
        apply_fast_heartbeat( ca );
        ca.listen_endpoint = "tcp/127.0.0.1:0";
        auto be = std::make_unique<yymw::CoreBackend>( ca );
        if ( !be->initialize() )
        {
            _exit( 2 );
        }
        const std::uint16_t port = be->listen_port();
        if ( ::write( port_pipe[ 1 ], &port, sizeof( port ) )
             != static_cast<ssize_t>( sizeof( port ) ) )
        {
            _exit( 3 );
        }
        // 给 B 足够时间建连；随后冻结进程（socket 不关、无 FIN）→ B 侧
        // peer_timeout 判死 keepalive_timeout
        std::this_thread::sleep_for( 2s );
        ::raise( SIGSTOP );
        for ( ;; )
        {
            ::pause();  // 若被 SIGCONT 唤醒则挂住，等待父进程 SIGKILL
        }
        _exit( 0 );
    }
    ::close( port_pipe[ 1 ] );

    // ---- 父进程：节点 B（观察方）----
    std::uint16_t port = 0;
    REQUIRE( ::read( port_pipe[ 0 ], &port, sizeof( port ) )
             == static_cast<ssize_t>( sizeof( port ) ) );
    REQUIRE( port != 0 );
    ::close( port_pipe[ 0 ] );

    yymw::Config cb = yymw::Config::create_default();
    cb.node_name = "ka-node-B";
    apply_fast_heartbeat( cb );
    auto B = std::make_unique<yymw::Middleware>();
    CHECK( B->initialize( cb ) );

    std::mutex m;
    std::condition_variable cv;
    bool up_seen = false;
    std::string down_reason;
    yymw::ErrorCode down_code = yymw::ErrorCode::Ok;
    CHECK( B->set_peer_event_callback(
        [ & ]( yymw::PeerEventKind k, const yymw::PeerEventInfo& i )
        {
            std::lock_guard<std::mutex> lk( m );
            if ( k == yymw::PeerEventKind::Up )
            {
                up_seen = true;
            }
            else
            {
                down_reason = i.reason;
                down_code   = i.error;
            }
            cv.notify_all();
        } ) );

    // 回调注册后再发起连接（经定向订阅端点），保证 Up/Down 事件均可观测
    auto sub = B->create_subscriber(
        "ka/topic", []( const yymw::Message& ) {}, "tcp/127.0.0.1:" + std::to_string( port ) );
    CHECK( sub != nullptr );

    // 1) Up 事件（3s 内）
    {
        std::unique_lock<std::mutex> lk( m );
        const bool ok = cv.wait_for( lk, 3s, [&] { return up_seen; } );
        CHECK( ok );
    }

    // 2) Down 事件：keepalive_timeout / TransportHeartbeatTimeout（5s 内；
    //    正常路径 = 600ms 判死 + 余量）
    {
        std::unique_lock<std::mutex> lk( m );
        const bool ok = cv.wait_for( lk,
                                     5s,
                                     [&]
                                     { return !down_reason.empty(); } );
        CHECK( ok );
        CHECK( down_reason == "keepalive_timeout" );
        CHECK( down_code == yymw::ErrorCode::TransportHeartbeatTimeout );
    }

    // 清理：SIGKILL 冻结的子进程（SIGKILL 对 STOP 进程同样生效）
    ::kill( child, SIGKILL );
    int status = 0;
    ::waitpid( child, &status, 0 );

    sub->shutdown();
    B->shutdown();
}
