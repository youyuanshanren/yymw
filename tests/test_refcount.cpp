#include <cstdio>
#include <cstdlib>
#include <string>

#include "yyshm/refcount.h"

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
    constexpr std::size_t kSize = 4096;
    void* mem = std::aligned_alloc( 64, kSize );
    CHECK( mem != nullptr );

    auto* header = static_cast<yyshm::ShmHeader*>( mem );
    yyshm::init_header( header,
                       yyshm::Protocol::Posix,
                       kSize,
                       1,
                       "/yymw_refcount",
                       1,
                       1 );

    CHECK( header->refcount.load() == 1 );
    CHECK( yyshm::retain( header ) == 2 );
    CHECK( yyshm::release( header ) == 1 );
    CHECK( yyshm::release( header ) == 0 );

    // 归零后不可再 retain
    CHECK( yyshm::retain( header ) == 0 );

    std::string err;
    CHECK( yyshm::validate_header( header, yyshm::Protocol::Posix, &err ) );
    yyshm::mark_dead( header );
    CHECK( !yyshm::validate_header( header, yyshm::Protocol::Posix, &err ) );

    std::free( mem );
    std::printf( "test_refcount: PASS\n" );
    return 0;
}

#undef CHECK
