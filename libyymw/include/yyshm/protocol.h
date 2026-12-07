/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   共享内存协议标识
 * @file    protocol.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "yymw/platform.h"

namespace yyshm {

/************************************************************************
 * @brief   共享内存协议标识
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 低号段为内置协议，0x10000 起为第三方定制协议。
 * 描述符与能力通告都使用该编号。
 ************************************************************************/
enum class Protocol : std::uint32_t
{
    Invalid     = 0,
    Posix       = 1,  ///< Linux/macOS POSIX shm (/dev/shm)，可按名字 attach
    Ashmem      = 2,  ///< Android ASharedMemory/ashmem，必须传 fd
    Memfd       = 3,  ///< Linux/Android memfd_create，必须传 fd
    QnxPosix    = 4,  ///< QNX POSIX shm (/dev/shmem)，可按名字 attach
    QnxTypedMem = 5,  ///< QNX posix_typed_mem，物理连续内存
    ZenohNative = 6,  ///< zenoh-c 原生 SHM，仅 Linux，无描述符
    Dmabuf      = 7,  ///< dma-heap/dmabuf：Linux 内核机制，fd 可交硬件零拷贝
                      ///< Android 形态为 gralloc/AHardwareBuffer 句柄透传
    Win32 = 8,  ///< Windows 命名映射对象（CreateFileMapping/MapViewOfFile）
                ///< 跨进程按名字 attach，不需要传句柄
    CustomBase = 0x10000,
};

inline constexpr std::uint32_t kProtocolCustomBase =
    static_cast<std::uint32_t>( Protocol::CustomBase );

/************************************************************************
 * @brief   判断协议是否属于第三方定制协议号段
 * @param   p 待判断的协议
 * @return  true 表示协议编号不小于 CustomBase，false 表示属于内置协议
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline bool is_custom_protocol( Protocol p ) noexcept
{
    return static_cast<std::uint32_t>( p ) >= kProtocolCustomBase;
}

/************************************************************************
 * @brief   判断协议是否有效（非 Invalid）
 * @param   p 待判断的协议
 * @return  true 表示协议有效，false 表示协议为 Invalid
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline bool is_valid_protocol( Protocol p ) noexcept
{
    return p != Protocol::Invalid;
}

/************************************************************************
 * @brief   返回协议的名称字符串
 * @param   p 协议
 * @return  协议对应的名称字符串，定制协议返回 "custom"
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* protocol_name( Protocol p ) noexcept
{
    switch ( p )
    {
        case Protocol::Posix :
            return "posix";
        case Protocol::Ashmem :
            return "ashmem";
        case Protocol::Memfd :
            return "memfd";
        case Protocol::QnxPosix :
            return "qnx-posix";
        case Protocol::QnxTypedMem :
            return "qnx-typed-mem";
        case Protocol::ZenohNative :
            return "zenoh-native";
        case Protocol::Dmabuf :
            return "dmabuf";
        case Protocol::Win32 :
            return "win32";
        case Protocol::Invalid :
            return "invalid";
        default :
            return "custom";
    }
}

/************************************************************************
 * @brief   返回当前编译平台的默认共享内存协议
 * @return  当前平台对应的默认协议，未知平台返回 Invalid
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline constexpr Protocol default_platform_protocol() noexcept
{
#if YYMW_PLATFORM_WINDOWS
    return Protocol::Win32;
#elif YYMW_PLATFORM_ANDROID
    return Protocol::Ashmem;
#elif YYMW_PLATFORM_QNX
    return Protocol::QnxPosix;
#elif YYMW_PLATFORM_APPLE || YYMW_PLATFORM_LINUX
    return Protocol::Posix;
#else
    return Protocol::Invalid;
#endif
}

/************************************************************************
 * @brief   协议集合（位图），用于能力通告
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class ProtocolSet
{
public:
    /************************************************************************
     * @brief   构造空的协议集合
     * **********************************************************************
     * @remarks
     * 协议集合（位图），用于能力通告
     ************************************************************************/
    ProtocolSet() = default;

    /************************************************************************
     * @brief   向协议集合中添加指定协议
     * @param   p 要添加的协议
     * **********************************************************************
     * @remarks
     * 仅当协议编号小于 kMaxProtocols（64）时生效
     ************************************************************************/
    void add( Protocol p )
    {
        const auto idx = static_cast<std::uint32_t>( p );
        if ( idx < kMaxProtocols )
        {
            bits_ |= ( 1ull << idx );
        }
    }

    /************************************************************************
     * @brief   判断协议集合中是否包含指定协议
     * @param   p 待查询的协议
     * @return  true 表示集合中包含该协议，false 表示不包含或编号越界
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool contains( Protocol p ) const noexcept
    {
        const auto idx = static_cast<std::uint32_t>( p );
        return idx < kMaxProtocols && ( bits_ & ( 1ull << idx ) ) != 0;
    }

    /************************************************************************
     * @brief   判断协议集合是否为空
     * @return  true 表示集合为空，false 表示已包含协议
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool empty() const noexcept { return bits_ == 0; }

    /************************************************************************
     * @brief   返回协议集合的位图表示
     * @return  集合对应的 64 位位图
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t bits() const noexcept { return bits_; }

    /************************************************************************
     * @brief   以列表形式返回集合中的所有协议
     * @return  集合中已添加的协议列表
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::vector<Protocol> list() const
    {
        std::vector<Protocol> out;
        for ( std::uint32_t i = 0; i < kMaxProtocols; ++i )
        {
            if ( ( bits_ & ( 1ull << i ) ) != 0 )
            {
                out.push_back( static_cast<Protocol>( i ) );
            }
        }
        return out;
    }

    static constexpr std::uint32_t kMaxProtocols = 64;

private:
    std::uint64_t bits_ = 0;
};

/************************************************************************
 * @brief   fd 传递方式
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
enum class FdMethod : std::uint8_t
{
    None      = 0,
    ScmRights = 1,  ///< AF_UNIX + SCM_RIGHTS
    BinderFd  = 2,  ///< Android Binder（可选，非本库默认）
    VendorIpc = 3,  ///< 厂商私有 IPC
};

/************************************************************************
 * @brief   返回 fd 传递方式的名称字符串
 * @param   m fd 传递方式
 * @return  传递方式对应的名称字符串，未知方式返回 "none"
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* fd_method_name( FdMethod m ) noexcept
{
    switch ( m )
    {
        case FdMethod::ScmRights :
            return "scm-rights";
        case FdMethod::BinderFd :
            return "binder";
        case FdMethod::VendorIpc :
            return "vendor";
        default :
            return "none";
    }
}

/************************************************************************
 * @brief   节点 SHM 能力，用于 yymw/@cap/<uuid> 通告与阶段 4 协商
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct ShmCapability
{
    std::string backend;    ///< "zenohc" / "zenohpico"
    ProtocolSet protocols;  ///< 支持的共享内存协议
    std::vector<FdMethod> fd_methods;
    std::uint64_t max_segment = 0;   ///< 单段最大字节数
    std::uint32_t alignment   = 64;  ///< 最大对齐要求
    bool supports_name_attach = false;
    bool supports_cross_os    = false;
};

}  // namespace yyshm
