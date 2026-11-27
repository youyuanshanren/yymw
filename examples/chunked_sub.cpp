// =============================================================================
// chunked_sub —— 大帧分块订阅示例（雷达点云等）
//
// 用法：
//   ./yymw_chunk_sub --connect tcp/PC_IP:7470 --duration 15
// =============================================================================

#include <yymw/chunked.h>
#include <yymw/middleware.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace
{

yymw::ShmMode parseShm( const std::string& s )
{
    if ( s == "native" )   { return yymw::ShmMode::Native; }
    if ( s == "external" ) { return yymw::ShmMode::External; }
    if ( s == "disabled" ) { return yymw::ShmMode::Disabled; }
    return yymw::ShmMode::Auto;
}

// 与发布端严格一致
inline std::uint8_t pattern( std::uint64_t frame_id, std::size_t i )
{
    return static_cast<std::uint8_t>( ( frame_id * 131u ) + i * 7u );
}

void usage( const char* argv0 )
{
    std::printf(
        "用法: %s [选项]\n"
        "  --listen <endpoint>   监听\n"
        "  --connect <endpoint>  连接（默认 tcp/127.0.0.1:7470）\n"
        "  --topic <keyexpr>     主题（默认 radar/points）\n"
        "  --duration <sec>      运行时长，0=一直跑（默认 10）\n"
        "  --shm <auto|native|external|disabled>  默认 auto\n"
        "  --no-verify           只统计，不校验内容\n",
        argv0 );
}

}  // namespace

int main( int argc, char** argv )
{
    std::string listen   = "";
    std::string connect  = "tcp/127.0.0.1:7470";
    std::string topic    = "radar/points";
    std::string shm      = "auto";
    double      duration = 10.0;
    bool        verify   = true;

    for ( int i = 1; i < argc; ++i )
    {
        const std::string a = argv[i];
        auto next = [&]( std::string& out ) -> bool
        {
            if ( i + 1 >= argc ) { return false; }
            out = argv[++i];
            return true;
        };
        std::string v;
        if ( a == "-h" || a == "--help" ) { usage( argv[0] ); return 0; }
        else if ( a == "--listen" && next( v ) )  { listen = v; connect.clear(); }
        else if ( a == "--connect" && next( v ) ) { connect = v; }
        else if ( a == "--topic" && next( v ) )   { topic = v; }
        else if ( a == "--shm" && next( v ) )     { shm = v; }
        else if ( a == "--duration" && next( v ) ) { duration = std::atof( v.c_str() ); }
        else if ( a == "--no-verify" )            { verify = false; }
        else { std::fprintf( stderr, "未知参数: %s\n", a.c_str() ); return 2; }
    }

    yymw::Config cfg      = yymw::Config::create_default();
    cfg.uuid             = "yymw-chunk-sub";
    cfg.connect_endpoint = connect;
    cfg.listen_endpoint  = listen;
    cfg.shm.mode         = parseShm( shm );
    cfg.shm.threshold    = 4096;

    yymw::Middleware& mw = yymw::MiddlewareFactory::get_or_create( "yymw_chunk_sub" );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[ERROR] yymw initialize failed\n" );
        return 1;
    }

    std::atomic<std::uint64_t> frames{ 0 };
    std::atomic<std::uint64_t> bytes{ 0 };
    std::atomic<std::uint64_t> bad{ 0 };
    std::atomic<std::uint64_t> last_size{ 0 };

    yymw::ChunkedSubscriber sub(
        mw, topic,
        [&]( std::uint64_t frame_id, const void* data, std::size_t size )
        {
            frames.fetch_add( 1, std::memory_order_relaxed );
            bytes.fetch_add( size, std::memory_order_relaxed );
            last_size.store( size, std::memory_order_relaxed );

            if ( !verify )
            {
                return;
            }
            const auto* p = static_cast<const std::uint8_t*>( data );
            for ( std::size_t i = 0; i < size; ++i )
            {
                if ( p[i] != pattern( frame_id, i ) )
                {
                    bad.fetch_add( 1, std::memory_order_relaxed );
                    std::fprintf( stderr,
                                  "[VERIFY] frame %llu mismatch at %zu: got %u want %u\n",
                                  static_cast<unsigned long long>( frame_id ), i,
                                  static_cast<unsigned>( p[i] ),
                                  static_cast<unsigned>( pattern( frame_id, i ) ) );
                    break;
                }
            }
        } );

    if ( !sub.is_initialized() )
    {
        std::fprintf( stderr, "[ERROR] create_subscriber(%s) failed\n", topic.c_str() );
        return 1;
    }

    std::printf( "[INFO] backend=%s shm=%s topic=%s %s\n",
                 mw.backend_name(), yymw::shm_mode_name( mw.effective_shm_mode() ),
                 topic.c_str(),
                 connect.empty() ? ( "listen=" + listen ).c_str()
                                 : ( "connect=" + connect ).c_str() );

    const auto start = std::chrono::steady_clock::now();
    auto       last  = start;
    std::uint64_t last_frames = 0;

    while ( true )
    {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed =
            std::chrono::duration<double>( now - start ).count();
        if ( duration > 0.0 && elapsed >= duration )
        {
            break;
        }

        if ( std::chrono::duration<double>( now - last ).count() >= 1.0 )
        {
            const auto f = frames.load();
            std::printf( "[STAT] frames=%llu fps=%.1f bytes=%llu last=%llu "
                         "chunks=%llu recv_bytes=%llu drop_frames=%llu "
                         "dup=%llu malformed=%llu inflight=%zu bad=%llu\n",
                         static_cast<unsigned long long>( f ),
                         static_cast<double>( f - last_frames ),
                         static_cast<unsigned long long>( bytes.load() ),
                         static_cast<unsigned long long>( last_size.load() ),
                         static_cast<unsigned long long>( sub.received_chunks() ),
                         static_cast<unsigned long long>( sub.received_bytes() ),
                         static_cast<unsigned long long>( sub.dropped_frames() ),
                         static_cast<unsigned long long>( sub.duplicate_chunks() ),
                         static_cast<unsigned long long>( sub.malformed_chunks() ),
                         sub.inflight_frames(),
                         static_cast<unsigned long long>( bad.load() ) );
            std::fflush( stdout );
            last        = now;
            last_frames = f;
        }

        sub.purge_expired();
        std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
    }

    std::printf( "[RESULT] frames=%llu bytes=%llu drop_frames=%llu "
                 "dup=%llu malformed=%llu bad=%llu\n",
                 static_cast<unsigned long long>( frames.load() ),
                 static_cast<unsigned long long>( bytes.load() ),
                 static_cast<unsigned long long>( sub.dropped_frames() ),
                 static_cast<unsigned long long>( sub.duplicate_chunks() ),
                 static_cast<unsigned long long>( sub.malformed_chunks() ),
                 static_cast<unsigned long long>( bad.load() ) );

    sub.shutdown();
    yymw::MiddlewareFactory::shutdown( "yymw_chunk_sub" );
    return 0;
}
