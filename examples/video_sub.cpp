// ======================================================================
// 视频帧接收端：校验帧头/校验和，并观测共享内存引用计数
//
// 两个本程序实例 + 一个 video_pub 构成 1 发 2 收。
// rc_min/rc_max 是回调内看到的段 refcount：
//   1（发布端） + 本订阅端 1 + 另一订阅端（已 attach 时）1 = 2 或 3
// ======================================================================

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <thread>

#include "yyshm/refcount.h"
#include "yymw/middleware.h"
#include "yymw/subscriber.h"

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
    yymw::Config cfg       = yymw::Config::create_default();
    cfg.uuid              = "video-sub";
    cfg.shm.mode          = yymw::ShmMode::External;
    cfg.shm.retire_grace_ms = 10000;
    cfg.connect_endpoint  = "tcp/127.0.0.1:17480";

    std::string name      = "video-sub";
    int         expect    = 100;
    int         timeout_s = 30;

    bool          pooled          = false;
    std::size_t   pool_slot_size  = 8ull << 20;
    std::size_t   pool_slot_count = 8;
    std::uint32_t pool_wait_ms    = 1000;
    std::uint32_t pool_grace_ms   = 200;

    for ( int i = 1; i < argc; ++i )
    {
        const std::string arg = argv[i];
        if ( arg == "--connect" && i + 1 < argc )
        {
            cfg.connect_endpoint = argv[++i];
        }
        else if ( arg == "--name" && i + 1 < argc )
        {
            name = argv[++i];
        }
        else if ( arg == "--expect" && i + 1 < argc )
        {
            expect = std::atoi( argv[++i] );
        }
        else if ( arg == "--timeout" && i + 1 < argc )
        {
            timeout_s = std::atoi( argv[++i] );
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
    cfg.uuid = name;

    if ( pooled )
    {
        cfg.shm.alloc_mode      = yymw::ShmAllocMode::Pooled;
        cfg.shm.pool_slot_size  = pool_slot_size;
        cfg.shm.pool_slot_count = pool_slot_count;
        cfg.shm.pool_wait_ms    = pool_wait_ms;
        cfg.shm.pool_retire_grace_ms = pool_grace_ms;
    }

    auto& mw = yymw::MiddlewareFactory::get_or_create( name );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "[%s] initialize failed\n", name.c_str() );
        return 1;
    }

    std::atomic<int> received{ 0 };
    std::atomic<int> shm_count{ 0 };
    std::atomic<int> verify_fail{ 0 };

    std::mutex              mutex;
    std::condition_variable cv;
    std::uint64_t           rc_min = UINT64_MAX;
    std::uint64_t           rc_max = 0;

    auto sub = mw.create_subscriber(
        "video/frames",
        [ & ]( const yymw::Message& msg )
        {
            if ( !msg.is_shm() )
            {
                verify_fail.fetch_add( 1, std::memory_order_relaxed );
                return;
            }
            if ( msg.size() < sizeof( FrameHeader ) )
            {
                verify_fail.fetch_add( 1, std::memory_order_relaxed );
                return;
            }

            const auto* header =
                static_cast<const FrameHeader*>( msg.data() );
            if ( header->magic != kFrameMagic
                 || header->payload_size
                        != msg.size() - sizeof( FrameHeader ) )
            {
                verify_fail.fetch_add( 1, std::memory_order_relaxed );
                return;
            }

            const auto* payload =
                static_cast<const std::uint8_t*>( msg.data() )
                + sizeof( FrameHeader );
            if ( fnv1a( payload, header->payload_size )
                 != header->checksum )
            {
                verify_fail.fetch_add( 1, std::memory_order_relaxed );
                return;
            }

            // 观测跨进程引用计数（one-shot 为段计数，池化为 slot 计数）
            if ( auto segment = msg.segment(); segment )
            {
                const std::uint64_t rc = segment->refcount();
                std::lock_guard<std::mutex> lk( mutex );
                if ( rc < rc_min ) { rc_min = rc; }
                if ( rc > rc_max ) { rc_max = rc; }
            }

            received.fetch_add( 1, std::memory_order_relaxed );
            shm_count.fetch_add( 1, std::memory_order_relaxed );
            if ( received.load( std::memory_order_relaxed ) >= expect )
            {
                cv.notify_all();
            }
        } );

    if ( !sub )
    {
        std::fprintf( stderr, "[%s] create_subscriber failed\n", name.c_str() );
        return 1;
    }

    std::printf( "[%s] backend=%s shm=%s alloc=%s expect=%d fds_before=%d\n",
                 name.c_str(),
                 mw.backend_name(),
                 yymw::shm_mode_name( mw.effective_shm_mode() ),
                 yymw::shm_alloc_mode_name( cfg.shm.alloc_mode ),
                 expect,
                 count_fds() );

    {
        std::unique_lock<std::mutex> lk( mutex );
        cv.wait_for( lk,
                     std::chrono::seconds( timeout_s ),
                     [ & ]
                     { return received.load( std::memory_order_relaxed )
                              >= expect; } );
    }

    // 留一点时间让另一订阅端与发布端完成释放
    std::this_thread::sleep_for( std::chrono::seconds( 1 ) );

    const int recv        = received.load( std::memory_order_relaxed );
    const int shm_recv    = shm_count.load( std::memory_order_relaxed );
    const int verify_bad  = verify_fail.load( std::memory_order_relaxed );
    const auto attach_bad = sub->attach_failures();
    const auto dup        = sub->duplicate_dropped();

    std::uint64_t rmin = 0;
    std::uint64_t rmax = 0;
    {
        std::lock_guard<std::mutex> lk( mutex );
        rmin = rc_min == UINT64_MAX ? 0 : rc_min;
        rmax = rc_max;
    }

    std::printf( "[%s] received=%d shm=%d verify_fail=%d attach_fail=%llu "
                 "dup=%llu rc_min=%llu rc_max=%llu fds_after=%d\n",
                 name.c_str(),
                 recv,
                 shm_recv,
                 verify_bad,
                 static_cast<unsigned long long>( attach_bad ),
                 static_cast<unsigned long long>( dup ),
                 static_cast<unsigned long long>( rmin ),
                 static_cast<unsigned long long>( rmax ),
                 count_fds() );

    sub->shutdown();
    yymw::MiddlewareFactory::shutdown_all();

    const bool ok = recv >= expect && verify_bad == 0 && attach_bad == 0;
    return ok ? 0 : 1;
}
