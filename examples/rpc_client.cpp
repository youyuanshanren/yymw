#include <cstdio>
#include <string>

#include "yymw/middleware.h"
#include "yymw/rpc_client.h"

// 用法：
//   yymw_rpc_client [config.json] [request]
int main( int argc, char** argv )
{
    auto& mw = yymw::MiddlewareFactory::get_or_create( "default" );

    const bool ok = argc > 1 ? mw.initialize( std::string( argv[1] ) )
                             : mw.initialize( yymw::Config::create_default() );
    if ( !ok )
    {
        std::fprintf( stderr, "initialize failed\n" );
        return 1;
    }

    auto client = mw.create_rpc_client( "demo/rpc" );
    if ( !client )
    {
        std::fprintf( stderr, "create_rpc_client failed\n" );
        return 1;
    }

    const std::string request = argc > 2 ? argv[2] : "ping";
    const std::string reply   = client->call( request, 3000 );

    std::printf( "backend=%s request=%s reply=%s\n",
                 mw.backend_name(),
                 request.c_str(),
                 reply.c_str() );

    client->shutdown();
    yymw::MiddlewareFactory::shutdown_all();
    return reply.empty() ? 2 : 0;
}
