// ======================================================================
// 视频帧发布端：发送 N 帧 × frame_size 字节（默认 100 × 1 MB = 100 MB）
//
// 每帧带 FrameHeader（magic/frame_id/payload_size/checksum），
// 用于两个订阅端做完整性校验与引用计数观测。
// ======================================================================

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <thread>

#include "yymw/middleware.h"
#include "yymw/publisher.h"

namespace {

constexpr std::uint32_t kFrameMagic = 0x5A46524Du;  // "ZFRM"

struct FrameHeader
{
    std::uint32_t magic;
    std::uint32_t frame_id;
    std::uint64_t payload_size;
    std::uint64_t checksum;
    std::uint64_t timestamp_ns;
};
static_assert( sizeof( FrameHeader ) == 32 );

std::uint64_t fnv1a( const void* data, std::size_t size )
{
    const auto* p = static_cast<const std::uint8_t*>( data );
    std::uint64_t h = 1469598103934665603ull;
    for ( std::size_t i = 0; i < size; ++i )
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

std::uint64_t now_ns()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch() )
            .count() );
}

std::uint64_t now_ms()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch() )
            .count() );
}

int count_fds()
{
    DIR* dir = ::opendir( "/proc/self/fd" );
    if ( dir == nullptr )
    {
        return -1;
    }
    int n = 0;
    while ( ::readdir( dir ) != nullptr )
    {
        ++n;
    }
    ::closedir( dir );
    return n > 3 ? n - 3 : n;
}

void sleep_ms( int ms )
{
    if ( ms > 0 )
    {
        std::this_thread::sleep_for( std::chrono::milliseconds( ms ) );
    }
}

yymw::ShmMode parse_mode( const std::string& s )
{
    if ( s == "native" ) { return yymw::ShmMode::Native; }
    if ( s == "external" ) { return yymw::ShmMode::External; }
    if ( s == "disabled" ) { return yymw::ShmMode::Disabled; }
    return yymw::ShmMode::Auto;
}

}  // namespace

int main( int argc, char** argv )
{
    yymw::Config cfg      = yymw::Config::create_default();
    cfg.uuid             = "video-pub";
    cfg.shm.mode         = yymw::ShmMode::External;
    cfg.shm.threshold    = 1024;
    cfg.shm.retire_grace_ms = 10000;
    cfg.listen_endpoint  = "tcp/127.0.0.1:17480";

    std::size_t frame_size   = 1u << 20;  // 1 MB
    int         frame_count  = 100;       // 100 MB
    int         burst        = 10;
    int         gap_ms       = 20;
    int         start_delay  = 5000;
    int         hold_ms      = 15000;

    bool          pooled          = false;
    std::size_t   pool_slot_size  = 0;  // 0 = 按首帧大小
    std::size_t   pool_slot_count = 8;
    std::uint32_t pool_wait_ms    = 1000;
    std::uint32_t pool_grace_ms   = 200;

    for ( int i = 1; i < argc; ++i )
    {
        const std::string arg = argv[i];
        if ( arg == "--listen" && i + 1 < argc )
        {
            cfg.listen_endpoint = argv[++i];
        }
        else if ( arg == "--frame-size" && i + 1 < argc )
        {
            frame_size = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--frames" && i + 1 < argc )
        {
            frame_count = std::atoi( argv[++i] );
        }
        else if ( arg == "--burst" && i + 1 < argc )
        {
            burst = std::atoi( argv[++i] );
        }
        else if ( arg == "--gap-ms" && i + 1 < argc )
        {
            gap_ms = std::atoi( argv[++i] );
        }
        else if ( arg == "--start-delay-ms" && i + 1 < argc )
        {
            start_delay = std::atoi( argv[++i] );
        }
        else if ( arg == "--hold-ms" && i + 1 < argc )
        {
            hold_ms = std::atoi( argv[++i] );
        }
        else if ( arg == "--grace-ms" && i + 1 < argc )
        {
            cfg.shm.retire_grace_ms =
                static_cast<std::uint32_t>( std::atoi( argv[++i] ) );
        }
        else if ( arg == "--max-chunk" && i + 1 < argc )
        {
            cfg.shm.max_chunk = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--segment-size" && i + 1 < argc )
        {
            cfg.shm.segment_size = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--alloc" && i + 1 < argc )
        {
            pooled = std::string( argv[++i] ) == "pooled";
        }
        else if ( arg == "--pool-slot-size" && i + 1 < argc )
        {
            pool_slot_size = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--pool-slot-count" && i + 1 < argc )
        {
            pool_slot_count = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--pool-wait-ms" && i + 1 < argc )
        {
            pool_wait_ms = static_cast<std::uint32_t>(
                std::atoi( argv[++i] ) );
        }
        else if ( arg == "--pool-grace-ms" && i + 1 < argc )
        {
            pool_grace_ms = static_cast<std::uint32_t>(
                std::atoi( argv[++i] ) );
        }
        else if ( arg == "--shm" && i + 1 < argc )
        {
            cfg.shm.mode = parse_mode( argv[++i] );
        }
    }

    if ( pooled )
    {
        cfg.shm.alloc_mode      = yymw::ShmAllocMode::Pooled;
        cfg.shm.pool_slot_size  = pool_slot_size != 0 ? pool_slot_size
                                                      : frame_size;
        cfg.shm.pool_slot_count = pool_slot_count;
        cfg.shm.pool_wait_ms    = pool_wait_ms;
        cfg.shm.pool_retire_grace_ms = pool_grace_ms;
    }

    auto& mw = yymw::MiddlewareFactory::get_or_create( "video-pub" );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[PUB] initialize failed\n" );
        return 1;
    }

    auto pub = mw.create_publisher( "video/frames" );
    if ( !pub )
    {
        std::fprintf( stderr, "[PUB] create_publisher failed\n" );
        return 1;
    }

    std::printf( "[PUB] backend=%s shm=%s alloc=%s frame_size=%zu frames=%d "
                 "total_mb=%.1f burst=%d gap_ms=%d grace_ms=%u "
                 "max_chunk_mb=%zu segment_mb=%zu pool_slot_mb=%zu "
                 "pool_slots=%zu\n",
                 mw.backend_name(),
                 yymw::shm_mode_name( mw.effective_shm_mode() ),
                 yymw::shm_alloc_mode_name( cfg.shm.alloc_mode ),
                 frame_size,
                 frame_count,
                 static_cast<double>( frame_size ) * frame_count / 1048576.0,
                 burst,
                 gap_ms,
                 cfg.shm.retire_grace_ms,
                 cfg.shm.max_chunk >> 20,
                 cfg.shm.segment_size >> 20,
                 cfg.shm.pool_slot_size >> 20,
                 cfg.shm.pool_slot_count );
    std::printf( "[PUB] fds_before=%d\n", count_fds() );

    sleep_ms( start_delay );

    int               sent = 0;
    const std::uint64_t t0 = now_ms();

    for ( int i = 0; i < frame_count; ++i )
    {
        auto buffer = pub->borrow( frame_size );
        if ( !buffer.valid() || buffer.size() < sizeof( FrameHeader ) )
        {
            std::fprintf( stderr, "[PUB] borrow failed at frame %d\n", i );
            break;
        }

        auto* header       = static_cast<FrameHeader*>( buffer.data() );
        header->magic      = kFrameMagic;
        header->frame_id   = static_cast<std::uint32_t>( i );
        header->payload_size = buffer.size() - sizeof( FrameHeader );
        header->timestamp_ns = now_ns();

        auto* payload =
            static_cast<std::uint8_t*>( buffer.data() ) + sizeof( FrameHeader );
        std::memset( payload, i & 0xFF, header->payload_size );
        if ( header->payload_size >= 8 )
        {
            const std::uint64_t marker =
                0xA5A5A5A500000000ull | static_cast<std::uint64_t>( i );
            std::memcpy( payload + header->payload_size - 8,
                         &marker,
                         sizeof( marker ) );
        }
        header->checksum = fnv1a( payload, header->payload_size );

        if ( !pub->publish( std::move( buffer ) ) )
        {
            std::fprintf( stderr, "[PUB] publish failed at frame %d\n", i );
            break;
        }
        ++sent;

        if ( burst > 0 && ( i + 1 ) % burst == 0 )
        {
            sleep_ms( gap_ms );
        }
    }

    const std::uint64_t elapsed = now_ms() - t0;
    std::printf( "[PUB] published=%d shm=%llu alloc_fail=%llu "
                 "elapsed_ms=%llu throughput_mb_s=%.1f\n",
                 sent,
                 static_cast<unsigned long long>( pub->shm_published_count() ),
                 static_cast<unsigned long long>( pub->alloc_failures() ),
                 static_cast<unsigned long long>( elapsed ),
                 elapsed == 0
                     ? 0.0
                     : ( static_cast<double>( sent ) * frame_size / 1048576.0
                         / ( static_cast<double>( elapsed ) / 1000.0 ) ) );

    if ( hold_ms > 0 )
    {
        std::printf( "[PUB] fds_after_publish=%d\n", count_fds() );
        sleep_ms( hold_ms );
        std::printf( "[PUB] fds_after_hold=%d\n", count_fds() );
    }

    pub->shutdown();
    yymw::MiddlewareFactory::shutdown_all();
    return sent == frame_count ? 0 : 1;
}
