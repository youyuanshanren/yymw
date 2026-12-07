/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   boot_id（重启变化，符合"共享内存域"语义）→ machine-id（稳定）
 * @file    common.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "common.h"

namespace yymw {
namespace core {

std::string resolve_host_id( std::string configured )
{
    if ( !configured.empty() )
    {
        return configured;
    }
    if ( const char* e = std::getenv( "YYMW_HOST_ID" ) )
    {
        if ( *e )
        {
            return e;
        }
    }
    // boot_id（重启变化，符合"共享内存域"语义）→ machine-id（稳定）
    auto read_file = []( const char* path, std::string& out ) -> bool
    {
        std::FILE* f = std::fopen( path, "rb" );
        if ( !f )
        {
            return false;
        }
        char buf[ 128 ] = { 0 };
        std::size_t n   = std::fread( buf, 1, sizeof( buf ) - 1, f );
        std::fclose( f );
        out.assign( buf, n );
        while ( !out.empty() && ( out.back() == '\n' || out.back() == '\r' ) )
        {
            out.pop_back();
        }
        return !out.empty();
    };
    std::string v;
    if ( read_file( "/proc/sys/kernel/random/boot_id", v ) )
    {
        return v;
    }
    if ( read_file( "/etc/machine-id", v ) )
    {
        return v;
    }
    if ( read_file( "/var/lib/dbus/machine-id", v ) )
    {
        return v;
    }
    // 兜底：随机 host_id（同机不同进程将判为不同域，保守：退化为纯网络路径）
    return "host-" + Uuid::random().hex().substr( 0, 12 );
}

std::uint32_t crc32( const void* data, std::size_t len )
{
    static std::uint32_t table[ 256 ];
    static bool init = false;
    if ( !init )
    {
        for ( std::uint32_t i = 0; i < 256; ++i )
        {
            std::uint32_t c = i;
            for ( int k = 0; k < 8; ++k )
            {
                c = ( c & 1 ) ? ( 0xEDB88320u ^ ( c >> 1 ) ) : ( c >> 1 );
            }
            table[ i ] = c;
        }
        init = true;
    }
    std::uint32_t c       = 0xFFFFFFFFu;
    const std::uint8_t* p = static_cast<const std::uint8_t*>( data );
    for ( std::size_t i = 0; i < len; ++i )
    {
        c = table[ ( c ^ p[ i ] ) & 0xff ] ^ ( c >> 8 );
    }
    return c ^ 0xFFFFFFFFu;
}

}  // namespace core
}  // namespace yymw
