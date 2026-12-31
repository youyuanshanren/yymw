// 注册表启动策略（retry/strict/fallback）与 Loopback Directory 无注册表互联测试。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#if defined( _WIN32 )
#include <process.h>
#else
#include <unistd.h>
#endif

#include "catch.hpp"

#include "pal/pal_socket.h"
#include "yymw/backend.h"
#include "yymw/config.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;
using yymw::Config;
using yymw::ErrorCode;
using yymw::ErrorInfo;
using yymw::Middleware;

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

int processId()
{
#if defined( _WIN32 )
    return ::_getpid();
#else
    return static_cast<int>( ::getpid() );
#endif
}

std::string uniqueInvalidSegment()
{
    static std::atomic<int> seq { 0 };
#if defined( _WIN32 )
    // Windows 命名映射名含不存在的对象目录分隔符，CreateFileMappingA 必失败
    return "/yymw_missing_" + std::to_string( processId() ) + "_"
           + std::to_string( seq.fetch_add( 1 ) ) + "\\seg";
#else
    // 非 Android POSIX 走 shm_open：含子目录的路径必失败；Android 为不存在
    // 父目录的普通文件路径。directory 哈希基于该段名，保证用例间端口隔离。
    return "/nonexistent_yymw_self_" + std::to_string( processId() ) + "_"
           + std::to_string( seq.fetch_add( 1 ) ) + "/seg";
#endif
}

std::uint16_t pickFreePort()
{
    std::uint16_t port = 0;
    int fd             = yymw::pal::tcpListen( "127.0.0.1", 0, &port );
    if ( fd >= 0 )
    {
        yymw::pal::closeFd( fd );
    }
    return port;
}

std::string validSegment()
{
    static std::atomic<int> seq { 0 };
    return "yymw_fb_test_" + std::to_string( processId() ) + "_"
           + std::to_string( seq.fetch_add( 1 ) );
}

Config makeBaseConfig( const char* name, const std::string& segment )
{
    Config c = Config::createDefault();
    c.node_name = name;
    c.discovery.scope   = "local";
    c.net.ipc_mode      = "tcp";
    c.registry.enabled  = true;
    c.registry.segment_name = segment;
    c.registry.heartbeat_ms = 100;
    c.registry.dead_ms      = 1000;
    c.registry.retry_initial_ms = 0;
    c.registry.retry_max_ms     = 0;
    c.registry.auto_connect     = true;
    return c;
}

Config makeFallbackConfig( const char* name,
                           const std::string& segment,
                           std::uint16_t port,
                           const std::string& token = {} )
{
    Config c = makeBaseConfig( name, segment );
    c.registry.startup_policy = "fallback";
    c.registry.fallback.transport = "tcp";
    c.registry.fallback.bootstrap_port = port;
    c.registry.fallback.token = token;
    return c;
}

class MockBackend final : public yymw::IBackendManager
{
public:
    explicit MockBackend( Config c ) : cfg_( std::move( c ) ) {}
    bool initialize() override { return false; }
    void shutdown() override {}
    bool isInitialized() const override { return false; }
    const Config& getConfig() const override { return cfg_; }
    const char* backendName() const override { return "mock"; }
    yymw::ShmMode effectiveShmMode() const override
    {
        return yymw::ShmMode::Disabled;
    }
    yyshm::ShmCapability shmCapability() const override { return {}; }
    yyshm::Provider* shmProvider() override { return nullptr; }
    std::unique_ptr<yymw::IPublisherBackend> createPublisher(
        const std::string& ) override
    {
        return nullptr;
    }
    std::unique_ptr<yymw::ISubscriberBackend> createSubscriber(
        const std::string&,
        yymw::Subscriber::MessageHandler ) override
    {
        return nullptr;
    }
    std::unique_ptr<yymw::IRpcServerBackend> createRpcServer(
        const std::string&,
        std::function<std::string( const std::string& )> ) override
    {
        return nullptr;
    }
    std::unique_ptr<yymw::IRpcClientBackend> createRpcClient(
        const std::string& ) override
    {
        return nullptr;
    }

private:
    Config cfg_;
};

}  // namespace

TEST_CASE( "registry startup policy: retry keeps startup and records error" )
{
    const std::string seg = uniqueInvalidSegment();
    Config c = makeBaseConfig( "retry-node", seg );
    c.registry.auto_connect = false;
    c.registry.startup_policy = "retry";
    Middleware m;
    CHECK( m.initialize( c ) );
    CHECK( m.lastError().ok() );
    auto st = m.stats();
    CHECK_FALSE( st.registry_active );
    CHECK_FALSE( st.registry_error.empty() );
    CHECK( st.registry_error.find( "影响" ) != std::string::npos );
    CHECK( st.registry_error.find( "建议" ) != std::string::npos );
    CHECK( st.registry_path == seg );
    CHECK( st.registry_mode == "shm" );
    CHECK( st.bootstrap_role == "none" );
    m.shutdown();
}

TEST_CASE( "registry startup policy: strict fails structured and reinitializes" )
{
    const std::string bad_seg = uniqueInvalidSegment();
    Config bad = makeBaseConfig( "strict-node", bad_seg );
    bad.registry.auto_connect = false;
    bad.registry.startup_policy = "strict";

    Middleware m;
    CHECK_FALSE( m.initialize( bad ) );
    const ErrorInfo err = m.lastError();
    CHECK_FALSE( err.ok() );
    CHECK( ( err.code == ErrorCode::RegistryUnavailable
            || err.code == ErrorCode::RegistryPermissionDenied ) );
    CHECK( err.detail.find( "registry 打开失败" ) != std::string::npos );
    CHECK( err.detail.find( "影响" ) != std::string::npos );
    CHECK( err.detail.find( "建议" ) != std::string::npos );
    CHECK( err.detail.find( bad_seg ) != std::string::npos );

    // 同一 Middleware 实例在目录恢复/更换合法配置后可重新初始化成功
    const std::string good_seg = validSegment();
    Config good = makeBaseConfig( "strict-node", good_seg );
    good.registry.auto_connect = false;
    good.registry.startup_policy = "retry";
    CHECK( m.initialize( good ) );
    CHECK( m.lastError().ok() );
    CHECK( m.stats().registry_active );
    m.shutdown();
    CHECK( m.lastError().ok() );
#if !defined( _WIN32 )
    ::unlink( ( std::string( "/dev/shm/" ) + good_seg ).c_str() );
#endif
}

TEST_CASE( "registry startup policy: disabled wins over strict and fallback" )
{
    Config c = makeBaseConfig( "disabled-node", uniqueInvalidSegment() );
    c.registry.enabled = false;
    c.registry.startup_policy = "strict";
    c.registry.auto_connect = false;
    Middleware m;
    CHECK( m.initialize( c ) );
    CHECK( m.lastError().ok() );
    auto st = m.stats();
    CHECK( st.registry_mode == "disabled" );
    CHECK( st.bootstrap_role == "none" );
    m.shutdown();
}

TEST_CASE( "middleware lastError: custom backend without override is MiddlewareError" )
{
    Config c = makeBaseConfig( "mock-node", uniqueInvalidSegment() );
    Middleware m( std::make_unique<MockBackend>( c ) );
    CHECK_FALSE( m.initialize( c ) );
    CHECK( m.lastError().code == ErrorCode::MiddlewareError );
    CHECK_FALSE( m.lastError().detail.empty() );
}

TEST_CASE( "registry fallback e2e: three nodes interconnect without registry" )
{
    const std::string seg = uniqueInvalidSegment();
    const std::uint16_t port = pickFreePort();
    REQUIRE( port != 0 );

    Config ca = makeFallbackConfig( "fb-A", seg, port );
    Config cb = makeFallbackConfig( "fb-B", seg, port );
    Config cc = makeFallbackConfig( "fb-C", seg, port );

    Middleware A, B, C;
    REQUIRE( A.initialize( ca ) );
    REQUIRE( B.initialize( cb ) );
    REQUIRE( C.initialize( cc ) );

    // 目录选举：一个 leader + 两个 follower，且对客户端不暴露非 loopback 地址
    auto rolesOk = [ & ] {
        auto sa = A.stats();
        auto sb = B.stats();
        auto sc = C.stats();
        int leaders = 0;
        int followers = 0;
        for ( auto* s : { &sa, &sb, &sc } )
        {
            if ( s->bootstrap_role == "leader" )
            {
                ++leaders;
            }
            else if ( s->bootstrap_role == "follower" )
            {
                ++followers;
            }
        }
        return leaders == 1 && followers == 2;
    };
    CHECK( waitUntil( 100, 50, rolesOk ) );

    auto stat = A.stats();
    CHECK_FALSE( stat.registry_active );
    CHECK( stat.registry_mode == "loopback_directory" );
    CHECK( stat.bootstrap_endpoint.find( "tcp/127.0.0.1:" )
           != std::string::npos );
    CHECK_FALSE( stat.bootstrap_generation.empty() );

    std::atomic<int> gotB { 0 };
    std::atomic<int> gotC { 0 };
    auto subB = B.createSubscriber(
        "fb/topic", [ & ]( const yymw::Message& ) { gotB.fetch_add( 1 ); } );
    auto subC = C.createSubscriber(
        "fb/topic", [ & ]( const yymw::Message& ) { gotC.fetch_add( 1 ); } );
    auto pubA = A.createPublisher( "fb/topic" );
    REQUIRE( subB != nullptr );
    REQUIRE( subC != nullptr );
    REQUIRE( pubA != nullptr );

    bool delivered = false;
    for ( int i = 0; i < 100 && !delivered; ++i )
    {
        CHECK( pubA->publish( "fallback-" + std::to_string( i ) ) );
        delivered = waitUntil(
            5, 50, [ & ] { return gotB.load() > 0 && gotC.load() > 0; } );
    }
    CHECK( delivered );

    subB->shutdown();
    subC->shutdown();
    pubA->shutdown();
    A.shutdown();
    B.shutdown();
    C.shutdown();
}

TEST_CASE( "registry fallback: token mismatch rejects follower" )
{
    const std::string seg = uniqueInvalidSegment();
    const std::uint16_t port = pickFreePort();
    REQUIRE( port != 0 );

    Config ca = makeFallbackConfig( "tok-A", seg, port, "secret-a" );
    Config cb = makeFallbackConfig( "tok-B", seg, port, "secret-b" );
    Middleware A, B;
    REQUIRE( A.initialize( ca ) );
    // 等 A 当选 Leader 后再启动 B，保证端口已被 A 占用
    CHECK( waitUntil( 60, 50, [ & ] {
        return A.stats().bootstrap_role == "leader";
    } ) );
    REQUIRE( B.initialize( cb ) );
    // 给 B 若干次连接/握手机会，token 不一致必须无法加入
    std::this_thread::sleep_for( 600ms );
    CHECK( B.stats().bootstrap_role != "follower" );
    CHECK( B.stats().bootstrap_role != "leader" );
    A.shutdown();
    B.shutdown();
}
