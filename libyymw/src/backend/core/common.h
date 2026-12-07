/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   16 字节节点标识
 * @file    common.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 自研后端内部通用工具：UUID、host_id、日志、字节读写。命名一律 yymw。
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

namespace yymw {
namespace core {

/************************************************************************
 * @brief   16 字节节点标识
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct Uuid
{
    std::array<std::uint8_t, 16> b {};

    static Uuid random()
    {
        Uuid u;
        std::random_device rd;
        std::mt19937_64 gen( ( static_cast<std::uint64_t>( rd() ) << 32 )
                             ^ rd() );
        for ( int i = 0; i < 16; ++i )
        {
            u.b[ i ] = static_cast<std::uint8_t>( gen() & 0xff );
        }
        // version 4 / variant 标志
        u.b[ 6 ] = static_cast<std::uint8_t>( ( u.b[ 6 ] & 0x0f ) | 0x40 );
        u.b[ 8 ] = static_cast<std::uint8_t>( ( u.b[ 8 ] & 0x3f ) | 0x80 );
        return u;
    }

    static Uuid from_hex( const std::string& hex )
    {
        Uuid u;
        std::size_t n = 0;
        for ( std::size_t i = 0; i + 1 < hex.size() && n < 16; i += 2 )
        {
            auto byte = []( char c ) -> int
            {
                if ( c >= '0' && c <= '9' )
                {
                    return c - '0';
                }
                if ( c >= 'a' && c <= 'f' )
                {
                    return c - 'a' + 10;
                }
                if ( c >= 'A' && c <= 'F' )
                {
                    return c - 'A' + 10;
                }
                return 0;
            };
            u.b[ n++ ] = static_cast<std::uint8_t>( ( byte( hex[ i ] ) << 4 )
                                                    | byte( hex[ i + 1 ] ) );
        }
        return u;
    }

    [[nodiscard]] std::string hex() const
    {
        static const char* k = "0123456789abcdef";
        std::string s;
        s.reserve( 32 );
        for ( auto x : b )
        {
            s.push_back( k[ x >> 4 ] );
            s.push_back( k[ x & 0x0f ] );
        }
        return s;
    }

    [[nodiscard]] bool nil() const
    {
        for ( auto x : b )
        {
            if ( x != 0 )
            {
                return false;
            }
        }
        return true;
    }
};

/************************************************************************
 * @brief   日志（写 stderr，受 YYMW_LOG 环境变量控制级别：0 关 ~ 3 详）
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline int log_level()
{
    static int lvl = []
    {
        const char* e = std::getenv( "YYMW_LOG" );
        return e ? std::atoi( e ) : 0;
    }();
    return lvl;
}

#define YYMW_CORE_LOG( level, ... )                        \
    do                                                     \
    {                                                      \
        if ( ::yymw::core::log_level() >= ( level ) )      \
        {                                                  \
            std::fprintf( stderr, "[yymw] " __VA_ARGS__ ); \
            std::fprintf( stderr, "\n" );                  \
        }                                                  \
    }                                                      \
    while ( 0 )

/************************************************************************
 * @brief   解析/生成 host_id（共享内存域 ID）：env → boot_id → machine-id
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string resolve_host_id( std::string configured );

/// 小端字节读写（线协议统一小端，DESIGN §10）
/************************************************************************
 * @brief   put u16le
 * @param   s
 * @param   v
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void put_u16le( std::string& s, std::uint16_t v )
{
    /************************************************************************
     * @brief   插入 back
     * @param   xff
     * @return  s.
     * **********************************************************************
     * @remarks
     ************************************************************************/
    s.push_back( static_cast<char>( v & 0xff ) );
    /************************************************************************
     * @brief   插入 back
     * @param   xff
     * @return  s.
     * **********************************************************************
     * @remarks
     ************************************************************************/
    s.push_back( static_cast<char>( ( v >> 8 ) & 0xff ) );
}

/************************************************************************
 * @brief   put u32le
 * @param   s
 * @param   v
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void put_u32le( std::string& s, std::uint32_t v )
{
    for ( int i = 0; i < 4; ++i )
    {
        /************************************************************************
         * @brief   插入 back
         * @param   xff
         * @return  s.
         * **********************************************************************
         * @remarks
         ************************************************************************/
        s.push_back( static_cast<char>( ( v >> ( 8 * i ) ) & 0xff ) );
    }
}

/************************************************************************
 * @brief   put u64le
 * @param   s
 * @param   v
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void put_u64le( std::string& s, std::uint64_t v )
{
    for ( int i = 0; i < 8; ++i )
    {
        /************************************************************************
         * @brief   插入 back
         * @param   xff
         * @return  s.
         * **********************************************************************
         * @remarks
         ************************************************************************/
        s.push_back( static_cast<char>( ( v >> ( 8 * i ) ) & 0xff ) );
    }
}

/************************************************************************
 * @brief   获取 u16le
 * @param   p
 * @return  std::uint16_t
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::uint16_t get_u16le( const char* p )
{
    return static_cast<std::uint16_t>( (std::uint8_t)p[ 0 ]
                                       | ( (std::uint8_t)p[ 1 ] << 8 ) );
}

/************************************************************************
 * @brief   获取 u32le
 * @param   p
 * @return  std::uint32_t
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::uint32_t get_u32le( const char* p )
{
    return static_cast<std::uint32_t>( std::uint8_t( p[ 0 ] ) )
           | ( static_cast<std::uint32_t>( std::uint8_t( p[ 1 ] ) ) << 8 )
           | ( static_cast<std::uint32_t>( std::uint8_t( p[ 2 ] ) ) << 16 )
           | ( static_cast<std::uint32_t>( std::uint8_t( p[ 3 ] ) ) << 24 );
}

/************************************************************************
 * @brief   获取 u64le
 * @param   p
 * @return  std::uint64_t
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::uint64_t get_u64le( const char* p )
{
    std::uint64_t v = 0;
    for ( int i = 0; i < 8; ++i )
    {
        v |= static_cast<std::uint64_t>( std::uint8_t( p[ i ] ) ) << ( 8 * i );
    }
    return v;
}

/// crc32（IEEE，用于帧校验，DESIGN §5.6）
/************************************************************************
 * @brief   crc32
 * @param   data
 * @param   len
 * @return  std::uint32_t
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::uint32_t crc32( const void* data, std::size_t len );

}  // namespace core
}  // namespace yymw
