// CoreBackend 注册表打开失败退避重试 + 不重启进程恢复自动建链 e2e
// （fix_plan C10，Android 真机重点验证）。
//
// 场景复刻事故的"注册表不可用"，但不重启设备/进程：
//   1) 把 registry.segment_dir 指向一个"同名普通文件"（<base> 是文件而非目录），
//      两个节点 initialize 后注册表 open 持续 ENOTDIR 失败，autoconn 守护按
//      retry_initial_ms 退避重试；此时 registry_active=false；
//   2) 外部修复路径：删除占位文件并 mkdir 成目录（等价现场恢复目录写权限/
//      挂载恢复），不重启任何进程；
//   3) 守护重试成功 → 注册表建段、补登记主题 → 两节点经注册表自动匹配建链，
//      subscriber 收到 publisher 数据。
//
// 仅 Android 启用真实用例（segment_dir 是 Android 普通文件实现专属）；
// 其他平台编译一个占位用例保持 ctest 目标有效。
#include "catch.hpp"

#if defined( __ANDROID__ )

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;

namespace {

bool waitUntil( int tries, int sleep_ms, const std::function<bool()>& fn )
{
    for ( int i = 0; i < tries; ++i )
    {
        if ( fn() )
        {
            return true;
        }
        std::this_thread::sleep_for( std::chrono::milliseconds( sleep_ms ) );
    }
    return fn();
}

std::string uniqueBase()
{
    return "/data/local/tmp/yymw_retry_"
           + std::to_string( static_cast<long>( ::getpid() ) );
}

yymw::Config makeRetryConfig( const char* name, const std::string& base )
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name = name;
    c.discovery.enabled = false;       // 只走注册表发现，隔离网络 beacon
    c.net.ipc_mode = "tcp";            // 专测 TCP 控制面自动建连
    c.registry.enabled = true;
    c.registry.segment_name = "retry_seg";
    c.registry.segment_dir = base;     // 启动时该路径是普通文件 → open 失败
    c.registry.heartbeat_ms = 100;
    c.registry.dead_ms = 300;
    c.registry.retry_initial_ms = 200; // 加快测试节奏
    c.registry.retry_max_ms = 1000;
    return c;
}

}  // namespace

TEST_CASE( "registry retry e2e: backend reconnects after path repaired" )
{
    const std::string base = uniqueBase();
    const std::string seg_path = base + "/retry_seg";
    ::unlink( seg_path.c_str() );
    ::unlink( base.c_str() );
    ::rmdir( base.c_str() );

    // 1) 用同名普通文件占据 base 路径 → base/retry_seg 打开返回 ENOTDIR。
    int fd = ::open( base.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0666 );
    REQUIRE( fd >= 0 );
    ::close( fd );

    // B 订阅端先启动（注册表不可用，初始化仍应成功——注册表是加速/发现层）。
    yymw::Config cb = makeRetryConfig( "retry-B", base );
    auto beB = std::make_unique<yymw::CoreBackend>( cb );
    yymw::CoreBackend* rb = beB.get();
    yymw::Middleware B( std::move( beB ) );
    REQUIRE( B.initialize( cb ) );

    std::atomic<int> got { 0 };
    auto sub = B.createSubscriber(
        "retry/topic",
        [ &got ]( const yymw::Message& ) { got.fetch_add( 1 ); } );
    REQUIRE( sub != nullptr );

    // A 发布端后启动，同样注册表失败、进入退避重试。
    yymw::Config ca = makeRetryConfig( "retry-A", base );
    auto beA = std::make_unique<yymw::CoreBackend>( ca );
    yymw::CoreBackend* ra = beA.get();
    yymw::Middleware A( std::move( beA ) );
    REQUIRE( A.initialize( ca ) );
    auto pub = A.createPublisher( "retry/topic" );
    REQUIRE( pub != nullptr );

    // 多次重试仍失败期间：注册表确实未激活（守护在持续重试而非静默放弃）。
    std::this_thread::sleep_for( 700ms );
    CHECK_FALSE( A.stats().registry_active );
    CHECK_FALSE( B.stats().registry_active );

    // 2) 外部修复路径（不重启进程/设备）：删占位文件，建成可写目录。
    REQUIRE( ::unlink( base.c_str() ) == 0 );
    REQUIRE( ::mkdir( base.c_str(), 0777 ) == 0 );

    // 3) 退避重试成功：两端 registry_active 恢复。
    CHECK( waitUntil( 80, 100, [ & ] {
        return A.stats().registry_active && B.stats().registry_active;
    } ) );

    // 主题补登记后自动匹配建链（SUB 重放到 A）。
    CHECK( waitUntil( 100, 100, [ & ] {
        return ra->hasRemoteSubscriber( "retry/topic" );
    } ) );

    // 建链后持续发布，订阅端收到数据（证明发现面恢复后数据面自愈）。
    bool delivered = false;
    for ( int i = 0; i < 50 && !delivered; ++i )
    {
        CHECK( pub->publish( "retry-" + std::to_string( i ) ) );
        delivered = waitUntil( 10, 50, [ & ] { return got.load() >= 5; } );
    }
    CHECK( delivered );
    CHECK( got.load() >= 5 );

    // 可观测计数：至少发生过一次退避重试成功。
    CHECK( A.stats().registry_reopens >= 1 );

    sub->shutdown();
    pub->shutdown();
    A.shutdown();
    B.shutdown();

    ::unlink( seg_path.c_str() );
    ::rmdir( base.c_str() );
}

#else

TEST_CASE( "registry retry e2e: Android-only scenario (stub on this platform)" )
{
    SUCCEED( "segment_dir file-backed registry is Android-specific" );
}

#endif
