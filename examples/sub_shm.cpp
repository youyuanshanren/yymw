#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "yymw/middleware.h"
#include "yymw/subscriber.h"

int main( int argc, char** argv )
{
    yymw::Config cfg = yymw::Config::create_default();
    cfg.uuid = "yymw-sub";
    int duration_s = 0;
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
        else if ( arg == "--duration" && i + 1 < argc )
        {
            duration_s = std::atoi( argv[++i] );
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
            // 池化分配：与发布端保持一致（三平台通用）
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

    auto& mw = yymw::MiddlewareFactory::get_or_create( "default" );
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "initialize failed\n" );
        return 1;
    }

    std::printf( "backend=%s shm=%s\n",
                 mw.backend_name(),
                 yymw::shm_mode_name( mw.effective_shm_mode() ) );

    auto sub = mw.create_subscriber(
        "demo/shm",
        []( const yymw::Message& msg )
        {
            const auto* p = static_cast<const char*>( msg.data() );
            std::printf( "recv size=%zu shm=%d first=%c\n",
                         msg.size(),
                         msg.is_shm() ? 1 : 0,
                         ( p != nullptr && msg.size() > 0 ) ? p[0] : '?' );
        } );

    if ( !sub )
    {
        return 1;
    }

    if ( duration_s > 0 )
    {
        std::this_thread::sleep_for( std::chrono::seconds( duration_s ) );
    }
    else
    {
        std::printf( "press Enter to exit\n" );
        (void)std::getchar();
    }

    std::printf( "received=%llu shm=%llu attach_fail=%llu dup=%llu\n",
                 static_cast<unsigned long long>( sub->received_count() ),
                 static_cast<unsigned long long>( sub->shm_received_count() ),
                 static_cast<unsigned long long>( sub->attach_failures() ),
                 static_cast<unsigned long long>( sub->duplicate_dropped() ) );

    sub->shutdown();
    yymw::MiddlewareFactory::shutdown_all();
    return 0;
}
