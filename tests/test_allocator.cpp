#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "yyshm/allocator.h"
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
    constexpr std::size_t kTotal = 1u << 20;
    void* mem = std::aligned_alloc( 64, kTotal );
    CHECK( mem != nullptr );

    auto* header = static_cast<yyshm::ShmHeader*>( mem );
    yyshm::init_header( header,
                       yyshm::Protocol::Posix,
                       kTotal,
                       1,
                       "/yymw_alloc",
                       1,
                       1 );

    auto* data_area =
        static_cast<std::uint8_t*>( mem ) + yyshm::ShmHeader::kHeaderSize;
    const std::size_t data_size = kTotal - yyshm::ShmHeader::kHeaderSize;

    for ( auto kind : { yyshm::AllocatorKind::Bump,
                        yyshm::AllocatorKind::FreeList } )
    {
        auto allocator = yyshm::make_allocator( kind );
        CHECK( allocator != nullptr );
        CHECK( allocator->init( header, data_area, data_size ) );

        auto a = allocator->allocate( 1000 );
        CHECK( a.ok );
        CHECK( a.offset >= 16 );
        CHECK( allocator->live_bytes() == 1000 );

        std::memset( data_area + a.offset, 0xAB, 1000 );

        allocator->deallocate( a.offset, a.chunk_index );
        CHECK( allocator->live_bytes() == 0 );
        CHECK( allocator->reset() );
    }

    std::free( mem );
    std::printf( "test_allocator: PASS\n" );
    return 0;
}

#undef CHECK
