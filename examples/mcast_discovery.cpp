// =============================================================================
// mcast_discovery —— zenoh 组播发现验证（PC zenohc <-> Android zenoh-pico）
//
// 两端都不指定 connect/listen 对端端点，只靠 multicast scouting 发现彼此，
// 并订阅同一个 topic 收发小消息，用来验证"只填主题、不填 IP"是否可行。
//
// 启动顺序（重要）：PC 先启动并进入 SCOUT 周期，Android 后启动；
//   pico 的 SCOUT 是一次性、超时仅 1000ms，顺序反了会发现失败。
//
// 用法（PC，zenohc，只指定组播出口网卡，不给 connect/listen）：
//   ./yymw_mcast_discovery sub --iface enx7e04238e3a50 --topic xms/test/mcast --duration 30
// 用法（Android，pico，**不配任何端点**，只 --peer）：
//   ./yymw_mcast_discovery pub --topic xms/test/mcast --count 20
//
// 坑：pico 一旦配了 listen/connect 就会走 multicast transport 通道（zenohc 不支持），
//     永远发现不了；必须保持 connect/listen 都为空。详见 docs/04-multicast-discovery.md。
// =============================================================================

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

namespace
{

void usage( const char* argv0 )
{
    std::printf(
        "用法: %s <pub|sub> [选项]\n"
        "  --topic <keyexpr>   主题（默认 xms/test/mcast；两端必须一致）\n"
        "  --iface <name>      组播网卡名（仅 PC zenohc 需要，如 enx7e04238e3a50）\n"
        "                      注意：Android pico 端不要传任何端点参数（含 --iface/--listen）\n"
        "  --count <n>         pub 发送条数（默认 20）\n"
        "  --interval-ms <n>   pub 发送间隔（默认 500）\n"
        "  --duration <sec>    sub 最长等待时间（默认 20）\n"
        "  --size <n>          消息字节数（默认 64）\n",
        argv0 );
}

}  // namespace

int main( int argc, char** argv )
{
    if ( argc < 2 )
    {
        usage( argv[0] );
        return 2;
    }

    const std::string role = argv[1];
    if ( role != "pub" && role != "sub" )
    {
        usage( argv[0] );
        return 2;
    }

    std::string topic  = "xms/test/mcast";
    std::string iface;
    int         count        = 20;
    int         interval_ms  = 500;
    int         duration_s   = 20;
    std::size_t payload_size = 64;

    for ( int i = 2; i < argc; ++i )
    {
        const std::string a = argv[i];
        auto next = [ & ]( std::string& v ) -> bool
        {
            if ( i + 1 >= argc ) { return false; }
            v = argv[++i];
            return true;
        };
        std::string v;
        if ( a == "-h" || a == "--help" ) { usage( argv[0] ); return 0; }
        else if ( a == "--topic" && next( v ) )       { topic = v; }
        else if ( a == "--iface" && next( v ) )       { iface = v; }
        else if ( a == "--count" && next( v ) )       { count = std::atoi( v.c_str() ); }
        else if ( a == "--interval-ms" && next( v ) ) { interval_ms = std::atoi( v.c_str() ); }
        else if ( a == "--duration" && next( v ) )    { duration_s = std::atoi( v.c_str() ); }
        else if ( a == "--size" && next( v ) )        { payload_size = static_cast<std::size_t>( std::strtoull( v.c_str(), nullptr, 10 ) ); }
        else
        {
            std::fprintf( stderr, "unknown arg: %s\n", a.c_str() );
            return 2;
        }
    }

    // 关键：peer 模式 + 不给任何 connect/listen 端点，只靠组播 scouting 建连。
    yymw::Config cfg = yymw::Config::create_default();
    cfg.uuid                = "mcast-" + role;
    cfg.peer_mode           = true;
    cfg.connect_endpoint.clear();
    cfg.listen_endpoint.clear();
    cfg.multicast_interface = iface;
    // connect/listen 必须保持为空：pico 一旦配端点就走 multicast transport（zenohc 不支持），
    // 只有纯 peer + 空端点才走标准 scouting。详见 docs/04-multicast-discovery.md。
    cfg.shm.mode            = yymw::ShmMode::Disabled;  // 小消息直接拷贝，避免 SHM 干扰发现验证

    auto& mw = yymw::MiddlewareFactory::get_or_create( cfg.uuid );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[%s] initialize failed\n", role.c_str() );
        return 1;
    }
    std::printf( "[%s] backend=%s peer=1 connect='%s' listen='%s' iface='%s' topic=%s\n",
                 role.c_str(), mw.backend_name(),
                 cfg.connect_endpoint.c_str(), cfg.listen_endpoint.c_str(),
                 iface.c_str(), topic.c_str() );
    std::fflush( stdout );

    if ( role == "pub" )
    {
        auto pub = mw.create_publisher( topic );
        if ( !pub )
        {
            std::fprintf( stderr, "[pub] create_publisher failed\n" );
            return 1;
        }
        // 给组播 scouting 一点时间完成邻居发现与路由建立
        std::this_thread::sleep_for( std::chrono::seconds( 3 ) );
        for ( int i = 0; i < count; ++i )
        {
            std::string payload( payload_size, '\0' );
            const std::string tag = "MCAST#" + std::to_string( i );
            std::memcpy( payload.data(), tag.data(),
                         std::min( tag.size(), payload.size() ) );
            const bool ok = pub->publish(
                reinterpret_cast<const std::uint8_t*>( payload.data() ),
                payload.size() );
            std::printf( "[pub] publish #%d %s\n", i, ok ? "ok" : "FAIL" );
            std::fflush( stdout );
            if ( !ok ) { break; }
            std::this_thread::sleep_for( std::chrono::milliseconds( interval_ms ) );
        }
    }
    else
    {
        std::atomic<int> received{ 0 };
        auto sub = mw.create_subscriber(
            topic,
            [ & ]( const yymw::Message& msg )
            {
                const int n = received.fetch_add( 1, std::memory_order_relaxed ) + 1;
                const auto* bytes =
                    static_cast<const unsigned char*>( msg.data() );
                std::printf( "[sub] recv #%d size=%zu first='%c'\n",
                             n, msg.size(),
                             ( bytes != nullptr && msg.size() > 0 )
                                 ? static_cast<char>( bytes[0] )
                                 : '?' );
                std::fflush( stdout );
            } );
        if ( !sub )
        {
            std::fprintf( stderr, "[sub] create_subscriber failed\n" );
            return 1;
        }
        std::this_thread::sleep_for( std::chrono::seconds( duration_s ) );
        std::printf( "[sub] TOTAL=%d\n", received.load( std::memory_order_relaxed ) );
        return received.load( std::memory_order_relaxed ) > 0 ? 0 : 1;
    }

    return 0;
}
