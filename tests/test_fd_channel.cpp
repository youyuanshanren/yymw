#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <string>

#include "yyshm/descriptor.h"
#include "yyshm/fd_channel.h"

#define CHECK( cond )                                                          \
    do                                                                         \
    {                                                                          \
        if ( !( cond ) )                                                       \
        {                                                                      \
            std::fprintf( stderr,                                              \
                          "CHECK failed: %s:%d: %s\n",                         \
                          __FILE__,                                            \
                          __LINE__,                                            \
                          #cond );                                             \
            return 1;                                                          \
        }                                                                      \
    } while ( 0 )

int main()
{
    yyshm::FdChannelOptions options;
    options.uuid        = "yymw-fd-test";
    options.verify_peer = true;

    std::string address;
    std::string err;
    auto server = yyshm::FdChannel::create_server( options, &address, &err );
    CHECK( server != nullptr );
    CHECK( !address.empty() );

    const int fd = ::open( "/dev/null", O_RDONLY );
    CHECK( fd >= 0 );

    yyshm::Descriptor desc;
    desc.finalize();
    desc.protocol   = static_cast<std::uint32_t>( yyshm::Protocol::Posix );
    desc.length     = 1;
    desc.segment_lo = 0x11223344;
    desc.segment_hi = 0x55667788;
    desc.generation = 3;

    CHECK( server->register_segment( desc.segment_lo,
                                     desc.segment_hi,
                                     desc.generation,
                                     fd ) );

    const int received = yyshm::FdChannel::request_fd( address, desc, 1000, &err );
    CHECK( received >= 0 );

    // /dev/null 读 0 字节即成功
    char    buffer[8] = {};
    const ssize_t n   = ::read( received, buffer, sizeof( buffer ) );
    CHECK( n == 0 );

    // 未注册的 segment 必须失败
    yyshm::Descriptor missing = desc;
    missing.segment_lo       = 0xDEADBEEF;
    const int bad = yyshm::FdChannel::request_fd( address, missing, 1000, &err );
    CHECK( bad < 0 );

    ::close( received );
    ::close( fd );
    server->stop();

    std::printf( "test_fd_channel: PASS\n" );
    return 0;
}

#undef CHECK
