// =============================================================================
// file_sub —— 大文件完整性传输测试（接收端）
//
// 收到完整一帧后落盘，并计算 FNV-1a 64；与发送端的 [FILE] 行比对即可确认
// 数据是否逐字节完整。
//
// 用法：
//   ./yymw_file_sub --out /data/local/tmp/recv.bin --connect tcp/192.168.42.1:7480
//   ./yymw_file_sub --out recv.bin --listen tcp/0.0.0.0:7480 --duration 300
// =============================================================================

#include <yymw/chunked.h>
#include <yymw/middleware.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace
{

std::size_t parseSize( const std::string& s )
{
    char* end = nullptr;
    unsigned long long v = std::strtoull( s.c_str(), &end, 10 );
    if ( end != nullptr && *end != '\0' )
    {
        const char u = static_cast<char>( std::tolower( *end ) );
        if ( u == 'k' ) { v <<= 10; }
        else if ( u == 'm' ) { v <<= 20; }
        else if ( u == 'g' ) { v <<= 30; }
    }
    return static_cast<std::size_t>( v );
}

yymw::ShmMode parseShm( const std::string& s )
{
    if ( s == "native" )   { return yymw::ShmMode::Native; }
    if ( s == "external" ) { return yymw::ShmMode::External; }
    if ( s == "disabled" ) { return yymw::ShmMode::Disabled; }
    return yymw::ShmMode::Auto;
}

std::uint64_t fnv1a64( const void* data, std::size_t n )
{
    const auto* p = static_cast<const std::uint8_t*>( data );
    std::uint64_t h = 1469598103934665603ull;
    for ( std::size_t i = 0; i < n; ++i )
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

bool writeFile( const std::string& path, const void* data, std::size_t size )
{
    FILE* f = std::fopen( path.c_str(), "wb" );
    if ( f == nullptr )
    {
        return false;
    }
    const std::size_t n = std::fwrite( data, 1, size, f );
    std::fflush( f );
    std::fclose( f );
    return n == size;
}

void usage( const char* argv0 )
{
    std::printf(
        "用法: %s [选项]\n"
        "  --out <path>           落盘路径（默认 /data/local/tmp/yymw_recv.bin）\n"
        "  --listen <endpoint>    监听\n"
        "  --connect <endpoint>   连接（默认 tcp/127.0.0.1:7480）\n"
        "  --topic <keyexpr>      主题（默认 yymw/file）\n"
        "  --shm <auto|native|external|disabled>  默认 auto\n"
        "  --duration <sec>       最长等待时间（默认 300）\n"
        "  --timeout-ms <n>       单帧重组超时（默认 10000）\n"
        "  --max-frame <N[K|M|G]> 单帧最大字节数（默认 1G）\n",
        argv0 );
}

}  // namespace

int main( int argc, char** argv )
{
    std::string out      = "/data/local/tmp/yymw_recv.bin";
    std::string listen;
    std::string connect  = "tcp/127.0.0.1:7480";
    std::string topic    = "yymw/file";
    std::string shm      = "auto";
    double      duration = 300.0;
    int         timeout_ms = 10000;
    std::size_t max_frame  = 1ull << 30;   // 1 GiB

    for ( int i = 1; i < argc; ++i )
    {
        const std::string a = argv[i];
        auto next = [&]( std::string& outv ) -> bool
        {
            if ( i + 1 >= argc ) { return false; }
            outv = argv[++i];
            return true;
        };
        std::string v;
        if ( a == "-h" || a == "--help" ) { usage( argv[0] ); return 0; }
        else if ( a == "--out" && next( out ) )        { }
        else if ( a == "--listen" && next( v ) )       { listen = v; connect.clear(); }
        else if ( a == "--connect" && next( v ) )      { connect = v; }
        else if ( a == "--topic" && next( v ) )        { topic = v; }
        else if ( a == "--shm" && next( v ) )          { shm = v; }
        else if ( a == "--duration" && next( v ) )     { duration = std::atof( v.c_str() ); }
        else if ( a == "--timeout-ms" && next( v ) )   { timeout_ms = std::atoi( v.c_str() ); }
        else if ( a == "--max-frame" && next( v ) )    { max_frame = parseSize( v ); }
        else { std::fprintf( stderr, "未知参数: %s\n", a.c_str() ); return 2; }
    }

    yymw::Config cfg      = yymw::Config::create_default();
    cfg.uuid             = "yymw-file-sub";
    cfg.connect_endpoint = connect;
    cfg.listen_endpoint  = listen;
    cfg.shm.mode         = parseShm( shm );
    cfg.shm.threshold    = 4096;

    yymw::Middleware& mw = yymw::MiddlewareFactory::get_or_create( "yymw_file_sub" );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[ERROR] yymw initialize failed\n" );
        return 1;
    }

    // 落盘成功后回 ACK，发送端以此判断「数据真的全部送达」而不是「本地发完」
    auto ack_pub = mw.create_publisher( topic + "/ack" );
    if ( !ack_pub )
    {
        std::fprintf( stderr, "[WARN] create_publisher(%s/ack) failed，"
                              "发送端只能靠超时等待\n", topic.c_str() );
    }

    std::atomic<bool>     done{ false };
    std::atomic<uint64_t> frames{ 0 };
    std::atomic<int>      write_fail{ 0 };
    std::string           done_path;
    std::uint64_t         done_size = 0;
    std::uint64_t         done_hash = 0;

    yymw::ChunkSubscriberOptions sop;
    sop.timeout_ms         = static_cast<std::uint32_t>( timeout_ms );
    sop.max_inflight_frames = 4;
    sop.max_buffered_bytes = max_frame * 2 + ( 64ull << 20 );
    sop.max_frame_bytes    = max_frame;
    // 进度打印：大文件传输期间能看到「是否还在动」
    sop.progress_every_chunks = 64;
    sop.progress_every_ms     = 2000;

    yymw::ChunkedSubscriber sub(
        mw, topic,
        [&]( std::uint64_t frame_id, const void* data, std::size_t size )
        {
            frames.fetch_add( 1, std::memory_order_relaxed );
            const std::uint64_t h = fnv1a64( data, size );

            // 落盘：保留最近一次，便于事后 pull 下来做 md5 比对
            if ( !writeFile( out, data, size ) )
            {
                write_fail.fetch_add( 1, std::memory_order_relaxed );
                std::fprintf( stderr, "[ERROR] 写文件失败: %s\n", out.c_str() );
            }
            else
            {
                done_path = out;
                done_size = size;
                done_hash = h;
                done.store( true, std::memory_order_release );
            }

            std::printf( "[RECV] frame_id=%llu size=%zu fnv1a64=0x%016llx out=%s\n",
                         static_cast<unsigned long long>( frame_id ), size,
                         static_cast<unsigned long long>( h ), out.c_str() );
            std::fflush( stdout );

            if ( ack_pub )
            {
                char ack[128];
                const int n = std::snprintf(
                    ack, sizeof( ack ), "ACK %llu %zu %016llx",
                    static_cast<unsigned long long>( frame_id ), size,
                    static_cast<unsigned long long>( h ) );
                if ( n > 0 && ack_pub->publish( ack, static_cast<std::size_t>( n ) ) )
                {
                    std::printf( "[ACK] frame_id=%llu sent\n",
                                 static_cast<unsigned long long>( frame_id ) );
                    std::fflush( stdout );
                }
            }
        },
        sop );

    if ( !sub.is_initialized() )
    {
        std::fprintf( stderr, "[ERROR] create_subscriber(%s) failed\n", topic.c_str() );
        return 1;
    }

    sub.set_progress_handler(
        []( std::uint64_t frame_id, std::uint32_t got, std::uint32_t total,
            std::uint64_t bytes, std::uint64_t total_size )
        {
            const double pct = total_size > 0
                ? 100.0 * static_cast<double>( bytes )
                      / static_cast<double>( total_size )
                : 0.0;
            std::printf( "[PROG] frame=%llu chunks=%u/%u bytes=%llu/%llu (%.1f%%)\n",
                         static_cast<unsigned long long>( frame_id ),
                         got, total,
                         static_cast<unsigned long long>( bytes ),
                         static_cast<unsigned long long>( total_size ),
                         pct );
            std::fflush( stdout );
        } );

    std::printf( "[INFO] backend=%s shm=%s topic=%s %s out=%s\n",
                 mw.backend_name(), yymw::shm_mode_name( mw.effective_shm_mode() ),
                 topic.c_str(),
                 connect.empty() ? ( "listen=" + listen ).c_str()
                                 : ( "connect=" + connect ).c_str(),
                 out.c_str() );
    std::printf( "[INFO] 等待大文件... (最长 %.0fs)\n", duration );
    std::fflush( stdout );

    const auto start       = std::chrono::steady_clock::now();
    auto       last_status = start;
    while ( true )
    {
        const auto   now     = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>( now - start ).count();
        if ( elapsed >= duration )
        {
            break;
        }
        // 收到并落盘成功后再停留 3s，确保 ACK 发出、文件系统落盘
        if ( done.load( std::memory_order_acquire ) && elapsed > 1.0 )
        {
            std::this_thread::sleep_for( std::chrono::milliseconds( 3000 ) );
            break;
        }

        // 心跳：每 5s 打印一次，用来区分「没数据」和「在慢慢传」
        if ( std::chrono::duration<double>( now - last_status ).count() >= 5.0 )
        {
            std::printf( "[WAIT] t=%.0fs frames=%llu chunks=%llu inflight=%zu "
                         "drop=%llu malformed=%llu\n",
                         elapsed,
                         static_cast<unsigned long long>( frames.load() ),
                         static_cast<unsigned long long>( sub.received_chunks() ),
                         sub.inflight_frames(),
                         static_cast<unsigned long long>( sub.dropped_frames() ),
                         static_cast<unsigned long long>( sub.malformed_chunks() ) );
            std::fflush( stdout );
            last_status = now;
        }

        sub.purge_expired();
        std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
    }

    std::printf( "[RESULT] frames=%llu done=%d write_fail=%d path=%s size=%llu "
                 "fnv1a64=0x%016llx drop_frames=%llu dup=%llu malformed=%llu\n",
                 static_cast<unsigned long long>( frames.load() ),
                 done.load() ? 1 : 0,
                 write_fail.load(),
                 done_path.c_str(),
                 static_cast<unsigned long long>( done_size ),
                 static_cast<unsigned long long>( done_hash ),
                 static_cast<unsigned long long>( sub.dropped_frames() ),
                 static_cast<unsigned long long>( sub.duplicate_chunks() ),
                 static_cast<unsigned long long>( sub.malformed_chunks() ) );
    std::fflush( stdout );

    sub.shutdown();
    yymw::MiddlewareFactory::shutdown( "yymw_file_sub" );
    return done.load() ? 0 : 3;
}
