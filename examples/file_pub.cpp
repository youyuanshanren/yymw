// =============================================================================
// file_pub —— 大文件完整性传输测试（发送端）
//
// 目的：验证 PC 能否通过 yymw 把一个大文件「完整」送到对端。
//       不追求吞吐，一次只发一帧（整文件），接收端落盘后比对 FNV-1a 64。
//
// 用法：
//   ./yymw_file_pub --file /path/big.bin --listen tcp/0.0.0.0:7480
//   ./yymw_file_pub --file big.bin --connect tcp/192.168.42.129:7480 --repeat 3
//
// 说明：
//   - 整文件作为「一帧」交给 ChunkedPublisher，内部按 --chunk 切块；
//   - 接收端需要一块能放下整文件的内存（默认上限 512MiB，可用 --max-frame 调）；
//   - 发送完成后打印 size 与 FNV-1a 64，与接收端输出比对即可。
// =============================================================================

#include <yymw/chunked.h>
#include <yymw/middleware.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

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

// FNV-1a 64：两端使用同一实现，便于逐位比对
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

void usage( const char* argv0 )
{
    std::printf(
        "用法: %s --file <path> [选项]\n"
        "  --file <path>          要发送的文件（必填）\n"
        "  --listen <endpoint>    监听（默认 tcp/0.0.0.0:7480）\n"
        "  --connect <endpoint>   连接（client 模式）\n"
        "  --topic <keyexpr>      主题（默认 yymw/file）\n"
        "  --chunk <N[K|M]>       分块大小（默认 256K）\n"
        "  --shm <auto|native|external|disabled>  默认 auto\n"
        "  --repeat <n>           重复发送次数（默认 1）\n"
        "  --interval-ms <n>      每次之间间隔（默认 1000）\n"
        "  --ack-timeout-ms <n>   等待接收端落盘 ACK 的超时（默认 300000）\n",
        argv0 );
}

}  // namespace

int main( int argc, char** argv )
{
    std::string file;
    std::string listen   = "tcp/0.0.0.0:7480";
    std::string connect;
    std::string topic    = "yymw/file";
    std::string shm      = "auto";
    std::size_t chunk    = 256u << 10;
    int         repeat   = 1;
    int         interval = 1000;
    int         ack_timeout_ms = 300000;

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
        else if ( a == "--file" && next( file ) )   { }
        else if ( a == "--listen" && next( v ) )    { listen = v; }
        else if ( a == "--connect" && next( v ) )   { connect = v; }
        else if ( a == "--topic" && next( v ) )     { topic = v; }
        else if ( a == "--shm" && next( v ) )       { shm = v; }
        else if ( a == "--chunk" && next( v ) )     { chunk = parseSize( v ); }
        else if ( a == "--repeat" && next( v ) )    { repeat = std::atoi( v.c_str() ); }
        else if ( a == "--interval-ms" && next( v ) ) { interval = std::atoi( v.c_str() ); }
        else if ( a == "--ack-timeout-ms" && next( v ) ) { ack_timeout_ms = std::atoi( v.c_str() ); }
        else { std::fprintf( stderr, "未知参数: %s\n", a.c_str() ); return 2; }
    }

    if ( file.empty() )
    {
        usage( argv[0] );
        return 2;
    }

    // ---- 读文件 ----
    FILE* f = std::fopen( file.c_str(), "rb" );
    if ( f == nullptr )
    {
        std::fprintf( stderr, "[ERROR] 打开失败: %s\n", file.c_str() );
        return 1;
    }
    std::fseek( f, 0, SEEK_END );
    const long n = std::ftell( f );
    std::fseek( f, 0, SEEK_SET );
    if ( n <= 0 )
    {
        std::fprintf( stderr, "[ERROR] 文件为空: %s\n", file.c_str() );
        std::fclose( f );
        return 1;
    }
    std::vector<std::uint8_t> data( static_cast<std::size_t>( n ) );
    const std::size_t got = std::fread( data.data(), 1, data.size(), f );
    std::fclose( f );
    if ( got != data.size() )
    {
        std::fprintf( stderr, "[ERROR] 读文件不完整: %zu/%zu\n", got, data.size() );
        return 1;
    }

    const std::uint64_t hash = fnv1a64( data.data(), data.size() );
    std::printf( "[FILE] path=%s size=%zu fnv1a64=0x%016llx\n",
                 file.c_str(), data.size(),
                 static_cast<unsigned long long>( hash ) );

    // ---- yymw ----
    yymw::Config cfg      = yymw::Config::create_default();
    cfg.uuid             = "yymw-file-pub";
    cfg.connect_endpoint = connect;
    cfg.listen_endpoint  = connect.empty() ? listen : "";
    cfg.shm.mode         = parseShm( shm );
    cfg.shm.threshold    = 4096;

    yymw::Middleware& mw = yymw::MiddlewareFactory::get_or_create( "yymw_file_pub" );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[ERROR] yymw initialize failed\n" );
        return 1;
    }
    auto pub = mw.create_publisher( topic );
    if ( !pub )
    {
        std::fprintf( stderr, "[ERROR] create_publisher(%s) failed\n", topic.c_str() );
        return 1;
    }

    // 接收端落盘成功后会回 "ACK <frame_id> <size> <fnv1a64>"。
    // 只有等到 ACK 才能确认「数据真的送达」，否则 publish() 返回只代表本地入队。
    std::atomic<std::uint64_t> ack_frame{ 0 };
    std::atomic<std::uint64_t> ack_size{ 0 };
    std::atomic<std::uint64_t> ack_hash{ 0 };
    auto ack_sub = mw.create_subscriber(
        topic + "/ack",
        [&]( const yymw::Message& m )
        {
            char buf[192] = { 0 };
            const std::size_t n = std::min( m.size(), sizeof( buf ) - 1 );
            if ( n > 0 && m.data() != nullptr )
            {
                std::memcpy( buf, m.data(), n );
            }
            unsigned long long fid = 0;
            unsigned long long sz  = 0;
            char               hs[32] = { 0 };
            if ( std::sscanf( buf, "ACK %llu %llu %31s", &fid, &sz, hs ) == 3 )
            {
                ack_size.store( sz, std::memory_order_relaxed );
                ack_hash.store( std::strtoull( hs, nullptr, 16 ),
                                std::memory_order_relaxed );
                ack_frame.store( fid, std::memory_order_release );
                std::printf( "[ACK-RX] frame=%llu size=%llu fnv1a64=0x%016llx\n",
                             fid, sz, static_cast<unsigned long long>(
                                 std::strtoull( hs, nullptr, 16 ) ) );
                std::fflush( stdout );
            }
        } );
    if ( !ack_sub )
    {
        std::fprintf( stderr, "[WARN] create_subscriber(%s/ack) failed，"
                              "将退化为固定等待\n", topic.c_str() );
    }

    yymw::ChunkPublisherOptions opt;
    opt.chunk_size = chunk;
    // 进度打印：大文件 publish() 是阻塞的，没有日志会误以为卡死
    opt.progress_every_chunks = 64;
    yymw::ChunkedPublisher cp( *pub, opt );

    cp.set_progress_handler(
        []( std::uint64_t frame_id, std::uint32_t sent, std::uint32_t total,
            std::uint64_t bytes, std::uint64_t total_size )
        {
            const double pct = total_size > 0
                ? 100.0 * static_cast<double>( bytes )
                      / static_cast<double>( total_size )
                : 0.0;
            std::printf( "[PROG] frame=%llu sent=%u/%u bytes=%llu/%llu (%.1f%%)\n",
                         static_cast<unsigned long long>( frame_id ),
                         sent, total,
                         static_cast<unsigned long long>( bytes ),
                         static_cast<unsigned long long>( total_size ),
                         pct );
            std::fflush( stdout );
        } );

    const std::size_t chunks =
        ( data.size() + cp.chunk_size() - 1 ) / cp.chunk_size();
    std::printf( "[INFO] backend=%s shm=%s topic=%s %s\n",
                 mw.backend_name(), yymw::shm_mode_name( mw.effective_shm_mode() ),
                 topic.c_str(),
                 connect.empty() ? ( "listen=" + listen ).c_str()
                                 : ( "connect=" + connect ).c_str() );
    std::printf( "[INFO] chunk=%zu -> %zu chunks/frame, repeat=%d interval=%dms\n",
                 cp.chunk_size(), chunks, repeat, interval );
    std::fflush( stdout );

    int failed_rounds = 0;
    for ( int r = 0; r < repeat; ++r )
    {
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = cp.publish( data.data(), data.size() );
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0 ).count();
        std::printf( "[SEND] round=%d/%d ok=%d size=%zu fnv1a64=0x%016llx "
                     "elapsed=%.1fms (%.2f MB/s, 本地入队耗时)\n",
                     r + 1, repeat, ok ? 1 : 0, data.size(),
                     static_cast<unsigned long long>( hash ), ms,
                     ms > 0.0 ? ( data.size() / 1024.0 / 1024.0 ) / ( ms / 1000.0 ) : 0.0 );
        std::fflush( stdout );

        const std::uint64_t sent_id = cp.last_frame_id();

        // 等接收端落盘 ACK：publish() 返回 ≠ 数据已送达
        if ( ack_sub && ok )
        {
            const auto deadline = std::chrono::steady_clock::now()
                + std::chrono::milliseconds( ack_timeout_ms );
            auto last_wait_log = std::chrono::steady_clock::now();
            while ( ack_frame.load( std::memory_order_acquire ) < sent_id
                    && std::chrono::steady_clock::now() < deadline )
            {
                std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
                if ( std::chrono::duration<double>(
                         std::chrono::steady_clock::now() - last_wait_log ).count() >= 5.0 )
                {
                    std::printf( "[WAIT-ACK] frame=%llu 已等 %.0fs（对端仍在收/落盘）\n",
                                 static_cast<unsigned long long>( sent_id ),
                                 std::chrono::duration<double>(
                                     std::chrono::steady_clock::now() - t0 ).count() );
                    std::fflush( stdout );
                    last_wait_log = std::chrono::steady_clock::now();
                }
            }

            const bool acked =
                ack_frame.load( std::memory_order_acquire ) >= sent_id;
            if ( acked )
            {
                std::printf( "[ACK] round=%d frame=%llu 对端已落盘 size=%llu "
                             "fnv1a64=0x%016llx hash_match=%d\n",
                             r + 1,
                             static_cast<unsigned long long>( sent_id ),
                             static_cast<unsigned long long>( ack_size.load() ),
                             static_cast<unsigned long long>( ack_hash.load() ),
                             ack_hash.load() == hash ? 1 : 0 );
            }
            else
            {
                ++failed_rounds;
                std::printf( "[ACK] round=%d frame=%llu 超时未收到 ACK\n",
                             r + 1, static_cast<unsigned long long>( sent_id ) );
            }
            std::fflush( stdout );
        }
        else if ( !ack_sub )
        {
            // 没有 ACK 通道时退回固定等待
            std::this_thread::sleep_for( std::chrono::milliseconds( 5000 ) );
        }

        if ( r + 1 < repeat && interval > 0 )
        {
            std::this_thread::sleep_for( std::chrono::milliseconds( interval ) );
        }
    }

    std::printf( "[RESULT] rounds=%d failed=%d\n", repeat, failed_rounds );
    std::fflush( stdout );

    pub->shutdown();
    yymw::MiddlewareFactory::shutdown( "yymw_file_pub" );
    return failed_rounds == 0 ? 0 : 4;
}
