#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace yyshm {

/************************************************************************
 * @brief 共享内存协议标识
 *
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
    CustomBase  = 0x10000,
};

inline constexpr std::uint32_t kProtocolCustomBase =
    static_cast<std::uint32_t>( Protocol::CustomBase );

inline bool is_custom_protocol( Protocol p ) noexcept
{
    return static_cast<std::uint32_t>( p ) >= kProtocolCustomBase;
}

inline bool is_valid_protocol( Protocol p ) noexcept
{
    return p != Protocol::Invalid;
}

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
        case Protocol::Invalid :
            return "invalid";
        default :
            return "custom";
    }
}

/// 协议集合（位图），用于能力通告
class ProtocolSet
{
public:
    ProtocolSet() = default;

    void add( Protocol p )
    {
        const auto idx = static_cast<std::uint32_t>( p );
        if ( idx < kMaxProtocols )
        {
            bits_ |= ( 1ull << idx );
        }
    }

    [[nodiscard]] bool contains( Protocol p ) const noexcept
    {
        const auto idx = static_cast<std::uint32_t>( p );
        return idx < kMaxProtocols && ( bits_ & ( 1ull << idx ) ) != 0;
    }

    [[nodiscard]] bool empty() const noexcept { return bits_ == 0; }
    [[nodiscard]] std::uint64_t bits() const noexcept { return bits_; }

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
 * @brief fd 传递方式
 ************************************************************************/
enum class FdMethod : std::uint8_t
{
    None       = 0,
    ScmRights  = 1,  ///< AF_UNIX + SCM_RIGHTS
    BinderFd   = 2,  ///< Android Binder（可选，非本库默认）
    VendorIpc  = 3,  ///< 厂商私有 IPC
};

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
 * @brief 节点 SHM 能力，用于 yymw/@cap/<uuid> 通告与阶段 4 协商
 ************************************************************************/
struct ShmCapability
{
    std::string backend;          ///< "zenohc" / "zenohpico"
    ProtocolSet protocols;        ///< 支持的共享内存协议
    std::vector<FdMethod> fd_methods;
    std::uint64_t max_segment = 0;  ///< 单段最大字节数
    std::uint32_t alignment   = 64; ///< 最大对齐要求
    bool supports_name_attach = false;
    bool supports_cross_os    = false;
};

}  // namespace yyshm
