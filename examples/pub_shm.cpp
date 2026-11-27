#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "yymw/middleware.h"
#include "yymw/publisher.h"

int main( int argc, char** argv )
{
    yymw::Config cfg = yymw::Config::create_default();
    cfg.uuid = "yymw-pub";
    std::size_t payload_size = 1u << 20;
    for ( int i = 1; i < argc; ++i )
    {
        const std::string arg = argv[i];
        if ( arg == "--connect" && i + 1 < argc )
        {
            cfg.connect_endpoint = argv[++i];
        }
        else if ( arg == "--listen" && i + 1 < argc )
        {
            cfg.listen_endpoint = argv[++i];
        }
        else if ( arg == "--peer" )
        {
            cfg.peer_mode = true;
        }
        else if ( arg == "--size" && i + 1 < argc )
        {
            payload_size = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--shm" && i + 1 < argc )
        {
            const std::string mode = argv[++i];
            cfg.shm.mode = mode == "native"     ? yymw::ShmMode::Native
                           : mode == "external" ? yymw::ShmMode::External
                           : mode == "disabled" ? yymw::ShmMode::Disabled
                                                : yymw::ShmMode::Auto;
        }
        else if ( arg == "--pool" )
        {
            // 池化分配：一片大内存按 slot 分发（三平台通用）
            cfg.shm.alloc_mode = yymw::ShmAllocMode::Pooled;
        }
        else if ( arg == "--slot-size" && i + 1 < argc )
        {
            cfg.shm.pool_slot_size = static_cast<std::size_t>(
                std::strtoull( argv[++i], nullptr, 10 ) );
        }
        else if ( arg == "--slots" && i + 1 < argc )
        {
            cfg.shm.pool_slot_count = static_cast<std::size_t>(
                std::strtoul( argv[++i], nullptr, 10 ) );
        }
        else
        {
            cfg.connect_endpoint = arg;
        }
    }
    cfg.shm.threshold = 1024;

    auto& mw = yymw::MiddlewareFactory::get_or_create( "default" );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "initialize failed\n" );
        return 1;
    }

    std::printf( "backend=%s shm=%s\n",
                 mw.backend_name(),
                 yymw::shm_mode_name( mw.effective_shm_mode() ) );

    auto pub = mw.create_publisher( "demo/shm" );
    if ( !pub )
    {
        return 1;
    }

    // 等对端完成匹配，避免首批消息被丢弃
    std::this_thread::sleep_for( std::chrono::seconds( 2 ) );

    const std::size_t kSize = payload_size;
    for ( int i = 0; i < 50; ++i )
    {
        auto buffer = pub->borrow( kSize );
        std::memset( buffer.data(), 'A' + ( i % 26 ), buffer.size() );
        if ( !pub->publish( std::move( buffer ) ) )
        {
            std::fprintf( stderr, "publish %d failed\n", i );
            break;
        }
        if ( i % 10 == 0 )
        {
            std::printf( "published #%d shm=%s\n",
                         i,
                         pub->shm_published_count() > 0 ? "yes" : "no" );
        }
        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
    }

    std::printf( "published=%llu shm=%llu alloc_fail=%llu\n",
                 static_cast<unsigned long long>( pub->published_count() ),
                 static_cast<unsigned long long>( pub->shm_published_count() ),
                 static_cast<unsigned long long>( pub->alloc_failures() ) );

    pub->shutdown();
    yymw::MiddlewareFactory::shutdown_all();
    return 0;
}
