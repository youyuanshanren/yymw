/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自研后端内部通用工具：UUID、host_id、日志、字节读写
 * @file    common.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 命名一律 yymw。
 ************************************************************************/

#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#include "yymw/log.h"

namespace yymw {
namespace core {

/************************************************************************
 * @brief   16 字节节点标识
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct Uuid
{
    std::array<std::uint8_t, 16> b {};

    /************************************************************************
     * @brief   生成随机 UUID
     * @return  返回新生成的 Uuid
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   从十六进制字符串解析 UUID
     * @param   hex 32 个十六进制字符组成的字符串
     * @return  返回解析得到的 Uuid
     * **********************************************************************
     * @remarks
     * 长度不足 16 字节时剩余字节为 0，非法字符按 0 处理
     ************************************************************************/
    static Uuid fromHex( const std::string& hex )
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

    /************************************************************************
     * @brief   将 UUID 输出为 32 位小写十六进制字符串
     * @return  返回十六进制字符串
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   判断 UUID 是否为全零
     * @return  true 表示全零；false 表示非全零
     * **********************************************************************
     * @remarks
     ************************************************************************/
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
 * @brief   读取日志级别（桥接到统一日志系统）
 * @return  返回当前数字日志级别：0 Error ~ 3 Debug；未设置环境变量时为 0
 * **********************************************************************
 * @remarks
 * 数字级别与统一日志级别映射：
 *   未设置 YYMW_LOG → Error（默认放行错误，避免失败日志被静默丢弃）
 *   YYMW_LOG=0 → None（显式全关）
 *   1 → Warning (输出警告及以上)
 *   2 → Info   (输出信息及以上)
 *   3 → Debug  (输出调试及以上)
 * 注意"未设置"与"显式 =0"必须区分：旧实现把两者都映射为 None，导致
 * registry open 失败等 Error 日志在未配 YYMW_LOG 的量产设备上完全不可见。
 * 环境变量 YYMW_LOG 仍可用于初始化（yytools/debug_simple.h 兼容）。
 ************************************************************************/
inline int logLevel()
{
    static int lvl = []
    {
        const char* e = std::getenv( "YYMW_LOG" );
        const bool unset = ( e == nullptr || e[ 0 ] == '\0' );
        int v = e ? std::atoi( e ) : 0;
        // 初始化统一日志级别（只在首次调用时生效）
        static bool initialized = false;
        if ( !initialized )
        {
            initialized = true;
            ::yymw::LogLevel mapped;
            if ( unset )
            {
                mapped = ::yymw::LogLevel::Error;  // 未设置：错误默认可见
            }
            else if ( v <= 0 )
            {
                mapped = ::yymw::LogLevel::None;  // 显式 0：全关
            }
            else if ( v >= 3 )
            {
                mapped = ::yymw::LogLevel::Debug;
            }
            else if ( v == 2 )
            {
                mapped = ::yymw::LogLevel::Info;
            }
            else
            {
                mapped = ::yymw::LogLevel::Warning;  // v == 1
            }
            ::yymw::setLogLevel( mapped );
        }
        return v;
    }();
    return lvl;
}

/// 旧数字级别 → 新枚举级别映射（保留兼容，逐步迁移到直接使用 YYMW_LOG_*）
#define YYMW_CORE_LOG( level, ... )                                            \
    do                                                                         \
    {                                                                          \
        if ( ::yymw::core::logLevel() >= ( level ) )                           \
        {                                                                      \
            /* 数字 0→Error, 1→Warning, 2→Info，与新级别枚举对齐 */              \
            ::yymw::LogLevel _lvl = ::yymw::LogLevel::Info;                    \
            if ( ( level ) <= 0 ) _lvl = ::yymw::LogLevel::Error;              \
            else if ( ( level ) == 1 ) _lvl = ::yymw::LogLevel::Warning;       \
            ::yymw::logDispatch( _lvl, __FILE__, __LINE__, __func__,           \
                                  __VA_ARGS__ );                                \
        }                                                                      \
    }                                                                          \
    while ( 0 )

/************************************************************************
 * @brief   解析或生成 host_id（共享内存域 ID）
 * @param   configured 显式配置的 host_id，可为空
 * @return  返回最终确定的 host_id 字符串
 * **********************************************************************
 * @remarks
 * 解析顺序：显式配置 → YYMW_HOST_ID 环境变量 → boot_id → machine-id
 ************************************************************************/
std::string resolveHostId( std::string configured );

/************************************************************************
 * @brief   向字符串尾部追加一个 16 位小端整数
 * @param   s 目标字符串
 * @param   v 待写入的 16 位无符号整数
 * **********************************************************************
 * @remarks
 * 线协议统一小端（DESIGN §10）
 ************************************************************************/
inline void putU16le( std::string& s, std::uint16_t v )
{
    s.push_back( static_cast<char>( v & 0xff ) );
    s.push_back( static_cast<char>( ( v >> 8 ) & 0xff ) );
}

/************************************************************************
 * @brief   向字符串尾部追加一个 32 位小端整数
 * @param   s 目标字符串
 * @param   v 待写入的 32 位无符号整数
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void putU32le( std::string& s, std::uint32_t v )
{
    for ( int i = 0; i < 4; ++i )
    {
        s.push_back( static_cast<char>( ( v >> ( 8 * i ) ) & 0xff ) );
    }
}

/************************************************************************
 * @brief   向字符串尾部追加一个 64 位小端整数
 * @param   s 目标字符串
 * @param   v 待写入的 64 位无符号整数
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void putU64le( std::string& s, std::uint64_t v )
{
    for ( int i = 0; i < 8; ++i )
    {
        s.push_back( static_cast<char>( ( v >> ( 8 * i ) ) & 0xff ) );
    }
}

/************************************************************************
 * @brief   从字节缓冲读取一个 16 位小端整数
 * @param   p 缓冲区首地址
 * @return  返回读取的 16 位无符号整数值
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::uint16_t getU16le( const char* p )
{
    return static_cast<std::uint16_t>( (std::uint8_t)p[ 0 ]
                                       | ( (std::uint8_t)p[ 1 ] << 8 ) );
}

/************************************************************************
 * @brief   从字节缓冲读取一个 32 位小端整数
 * @param   p 缓冲区首地址
 * @return  返回读取的 32 位无符号整数值
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::uint32_t getU32le( const char* p )
{
    return static_cast<std::uint32_t>( std::uint8_t( p[ 0 ] ) )
           | ( static_cast<std::uint32_t>( std::uint8_t( p[ 1 ] ) ) << 8 )
           | ( static_cast<std::uint32_t>( std::uint8_t( p[ 2 ] ) ) << 16 )
           | ( static_cast<std::uint32_t>( std::uint8_t( p[ 3 ] ) ) << 24 );
}

/************************************************************************
 * @brief   从字节缓冲读取一个 64 位小端整数
 * @param   p 缓冲区首地址
 * @return  返回读取的 64 位无符号整数值
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::uint64_t getU64le( const char* p )
{
    std::uint64_t v = 0;
    for ( int i = 0; i < 8; ++i )
    {
        v |= static_cast<std::uint64_t>( std::uint8_t( p[ i ] ) ) << ( 8 * i );
    }
    return v;
}

/************************************************************************
 * @brief   计算 IEEE CRC32 校验值
 * @param   data 数据缓冲区指针
 * @param   len 数据字节长度
 * @return  返回 CRC32 校验值
 * **********************************************************************
 * @remarks
 * 用于帧校验（DESIGN §5.6）
 ************************************************************************/
std::uint32_t crc32( const void* data, std::size_t len );

}  // namespace core
}  // namespace yymw
