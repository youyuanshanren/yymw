#include <cstdio>
#include <new>
#include <string>

#include "yyshm/pool.h"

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
    alignas( 64 ) unsigned char storage[sizeof( yyshm::PoolHeader )];
    auto* header = reinterpret_cast<yyshm::PoolHeader*>( storage );
    std::string err;

    CHECK( yyshm::init_pool_header( header, 1u << 20, 8, &err ) );
    CHECK( yyshm::validate_pool_header( header, &err ) );
    CHECK( header->slot_count == 8 );
    CHECK( header->slot_size == ( 1u << 20 ) );
    CHECK( header->slots[0].refcount.load() == 0 );
    CHECK( header->slots[7].length.load() == 0 );

    // slot CAS 0 -> 1 只能成功一次
    std::uint32_t expected = 0;
    CHECK( header->slots[0].refcount.compare_exchange_strong( expected, 1 ) );
    expected = 0;
    CHECK( !header->slots[0].refcount.compare_exchange_strong( expected, 1 ) );
    header->slots[0].refcount.store( 0 );

    CHECK( !yyshm::init_pool_header( header, 0, 8, &err ) );
    CHECK( !yyshm::init_pool_header( header, 1u << 20, 0, &err ) );
    CHECK( !yyshm::init_pool_header(
        header, 1u << 20, yyshm::kMaxPoolSlots + 1, &err ) );

    std::printf( "test_pool_header: PASS\n" );
    return 0;
}

#undef CHECK
