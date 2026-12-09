/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   共享内存描述符 — 线上固定布局，可直接 memcpy
 * @file    descriptor.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

#include "yyshm/protocol.h"

namespace yyshm {

/************************************************************************
 * @brief   描述符标志位
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
namespace desc_flags {
inline constexpr std::uint16_t kNameValid  = 1u << 0;  ///< name 可用于 shm_open
inline constexpr std::uint16_t kFdRequired = 1u << 1;  ///< 必须通过 fd 通道获取
inline constexpr std::uint16_t kAddressValid =
    1u << 2;  ///< address 有效（物理地址/厂商句柄）
inline constexpr std::uint16_t kEventValid = 1u << 3;  ///< event_id 有效
inline constexpr std::uint16_t kReadOnly   = 1u << 4;  ///< 接收端只读映射
inline constexpr std::uint16_t kCrossOs = 1u
                                          << 5;  ///< 跨 OS 定制段，禁止 fd/name
inline constexpr std::uint16_t kNoRefcount =
    1u << 6;  ///< 生命周期由 owner/厂商管理
inline constexpr std::uint16_t kPooled = 1u << 7;  ///< 段为池，chunk_index 有效
}  // namespace desc_flags

inline constexpr std::uint32_t kInvalidChunk = 0xFFFFFFFFu;

/************************************************************************
 * @brief   共享内存描述符 — 线上固定布局，可直接 memcpy
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 约定：
 *   - 所有多字节字段使用小端（目标平台均为小端）；
 *   - 新增字段只能追加到 reserved 区域，version 递增；
 *   - attach 端必须校验 magic/version/generation/范围。
 ************************************************************************/
struct Descriptor
{
    static constexpr std::uint32_t kMagic   = 0x5A53484Du;  // "YYSHM"
    static constexpr std::uint16_t kVersion = 1;
    static constexpr std::size_t kNameMax   = 96;

    std::uint32_t magic       = kMagic;
    std::uint16_t version     = kVersion;
    std::uint16_t flags       = 0;
    std::uint32_t protocol    = 0;  ///< yyshm::Protocol
    std::uint32_t header_size = 0;  ///< sizeof(Descriptor)

    std::uint64_t segment_lo       = 0;  ///< 段 id 低 64 位
    std::uint64_t segment_hi       = 0;  ///< 段 id 高 64 位
    std::uint64_t generation       = 0;  ///< 段复用代数，防 ABA
    std::uint64_t offset           = 0;  ///< 相对数据区
    std::uint64_t length           = 0;  ///< 有效载荷长度
    std::uint32_t chunk_index      = kInvalidChunk;
    std::int32_t owner_pid         = 0;
    std::uint64_t chunk_generation = 0;  ///< 池化 slot 代数，防 slot 复用 ABA

    std::uint64_t address       = 0;  ///< Custom：物理地址/厂商句柄
    std::uint64_t event_id      = 0;  ///< Custom：事件/门铃编号
    std::uint32_t payload_crc32 = 0;
    std::uint32_t name_len      = 0;  ///< name 实际长度（允许内嵌 '\0'）

    char name[ kNameMax ] = {};

    // ------------------------------------------------------------------
    // 便捷方法
    // ------------------------------------------------------------------

    /************************************************************************
     * @brief   填充描述符的 magic、version 与 header_size 字段
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void finalize() noexcept
    {
        magic       = kMagic;
        version     = kVersion;
        header_size = static_cast<std::uint32_t>( sizeof( Descriptor ) );
    }

    /************************************************************************
     * @brief   将 protocol 整型字段转换为 Protocol 枚举返回
     * @return  对应的 Protocol 枚举值
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] Protocol protocolEnum() const noexcept
    {
        return static_cast<Protocol>( protocol );
    }

    /************************************************************************
     * @brief   判断指定标志位是否已置位
     * @param   flag 待检查的标志位
     * @return  true 表示该标志位已置位，false 表示未置位
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool has( std::uint16_t flag ) const noexcept
    {
        return ( flags & flag ) != 0;
    }

    /************************************************************************
     * @brief   设置描述符名称并置位 kNameValid 标志
     * @param   n 要设置的名称字符串
     * **********************************************************************
     * @remarks
     * 名称最多保存 kNameMax-1 个字符，超出部分截断
     ************************************************************************/
    void setName( const std::string& n ) noexcept
    {
        const std::size_t n_copy =
            n.size() < ( kNameMax - 1 ) ? n.size() : ( kNameMax - 1 );
        std::memset( name, 0, sizeof( name ) );
        std::memcpy( name, n.data(), n_copy );
        name_len = static_cast<std::uint32_t>( n_copy );
        flags |= desc_flags::kNameValid;
    }

    /************************************************************************
     * @brief   按 name_len 提取描述符名称字符串
     * @return  由名称字节构成的字符串
     * **********************************************************************
     * @remarks
     * 注意：抽象 Unix socket 地址以 '\0' 开头，必须按 name_len 取，不能按 C
     * 字符串扫描
     ************************************************************************/
    [[nodiscard]] std::string nameString() const
    {
        std::size_t n = name_len;
        if ( n == 0 || n > kNameMax )
        {
            n = 0;
            while ( n < kNameMax && name[ n ] != '\0' )
            {
                ++n;
            }
        }
        return std::string( name, n );
    }

    /************************************************************************
     * @brief   校验描述符基础字段，不做平台相关检查
     * @param   err 可选的错误信息输出指针
     * @return  true 表示基础字段校验通过，false 表示校验失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool validate( std::string* err = nullptr ) const
    {
        if ( magic != kMagic )
        {
            if ( err )
            {
                *err = "descriptor: bad magic";
            }
            return false;
        }
        if ( version == 0 || version > kVersion )
        {
            if ( err )
            {
                *err = "descriptor: unsupported version";
            }
            return false;
        }
        if ( header_size < sizeof( Descriptor ) )
        {
            if ( err )
            {
                *err = "descriptor: short header";
            }
            return false;
        }
        if ( protocol == static_cast<std::uint32_t>( Protocol::Invalid ) )
        {
            if ( err )
            {
                *err = "descriptor: invalid protocol";
            }
            return false;
        }
        if ( length == 0 && offset == 0 && chunk_index == kInvalidChunk )
        {
            if ( err )
            {
                *err = "descriptor: empty payload";
            }
            return false;
        }
        return true;
    }
};

inline constexpr std::size_t kDescriptorSize = sizeof( Descriptor );

static_assert( std::is_trivially_copyable_v<Descriptor>,
               "Descriptor must be trivially copyable for wire transport" );
static_assert( kDescriptorSize <= 256,
               "Descriptor should stay small (fits in one control frame)" );

}  // namespace yyshm
