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

#if defined( _WIN32 )
// resolveHostId 的 MachineGuid 兜底依赖（注册表）
# include <windows.h>
# include <winreg.h>
#endif

namespace yymw {
namespace core {

std::string resolveHostId( std::string configured )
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
#if defined( _WIN32 )
    // Windows：注册表 MachineGuid（系统安装时生成，同机所有进程一致且重启
    // 不变）——语义对齐 machine-id。此前缺失导致同机多进程兜底为每进程随机
    // host_id → system_id 互异 → router 聚合建连（onDiscoveryAnnounce 的
    // n_router 判定）全部失效。
    {
        HKEY hKey = nullptr;
        // KEY_WOW64_64KEY：32 位进程在 64 位 Windows 上默认被 WOW64 重定向到
        // WOW6432Node 视图（该视图无 MachineGuid → ERROR_FILE_NOT_FOUND）；
        // 强制读 64 位视图。32 位 Windows 上该标志无效果，天然兼容。
        if ( ::RegOpenKeyExA( HKEY_LOCAL_MACHINE,
                              "SOFTWARE\\Microsoft\\Cryptography",
                              0,
                              KEY_READ | KEY_WOW64_64KEY,
                              &hKey )
             == ERROR_SUCCESS )
        {
            char guid[ 128 ] = { 0 };
            DWORD len        = sizeof( guid ) - 1;
            DWORD type       = 0;
            if ( ::RegQueryValueExA( hKey,
                                     "MachineGuid",
                                     nullptr,
                                     &type,
                                     (BYTE*)guid,
                                     &len )
                 == ERROR_SUCCESS
                 && type == REG_SZ
                 && len > 0 )
            {
                ::RegCloseKey( hKey );
                return std::string( guid );
            }
            ::RegCloseKey( hKey );
        }
    }
#endif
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
