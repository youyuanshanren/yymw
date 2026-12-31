/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Windows 本轮不实现共享内存数据面：退回拷贝/TCP 路径。
 * @file    shm_plane.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "shm_plane.h"

#include <cstring>

#include "common.h"

#include "yyshm/pool.h"
#include "common/platform_factories.h"

namespace yymw {
namespace core {

ShmPlane::ShmPlane() = default;

ShmPlane::~ShmPlane()
{
    shutdown();
}

bool ShmPlane::init( const ShmConfig& cfg )
{
    threshold_ = cfg.threshold;
    using namespace yyshm;
    if ( cfg.mode == ShmMode::Disabled )
    {
        return false;
    }

    // 池布局：显式 slot_size 优先，否则取单块上限；slot_count 钳到 [1,
    // kMaxPoolSlots]
    std::size_t slot_size    = cfg.pool_slot_size ? cfg.pool_slot_size
                                                  : cfg.max_chunk;
    std::uint32_t slot_count = static_cast<std::uint32_t>(
        cfg.pool_slot_count == 0 ? 8 : cfg.pool_slot_count );
    if ( slot_count > kMaxPoolSlots )
    {
        slot_count = kMaxPoolSlots;
    }
    const std::size_t total = poolTotalSize( slot_size, slot_count );

    // 内层 one-shot Provider：段需容纳整个池 + 段头。
    //   Linux/QNX：shm_open 按名 attach；Android：memfd + FdChannel 传 fd
    //   （bionic 无 shm_open，与旧 yymw 在安卓设备上已验证的实现一致）；
    //   Windows：CreateFileMappingA 命名映射（按名 attach，无需 fd 传递）。
    ProviderConfig icfg;
#if defined( _WIN32 )
    icfg.protocol = Protocol::Win32;
#elif YYMW_PLATFORM_QNX
    icfg.protocol = Protocol::QnxPosix;
#elif defined( __ANDROID__ )
    icfg.protocol = Protocol::Ashmem;
#else
    icfg.protocol = Protocol::Posix;
#endif
    icfg.segment_size = total + ( 256u << 10 );
    icfg.max_chunk    = total + ( 256u << 10 );
    icfg.alignment    = cfg.alignment ? cfg.alignment : 64;
#if defined( __ANDROID__ )
    // ashmem/memfd 无跨进程名字，fd 经 FdChannel（抽象 Unix socket +
    // SCM_RIGHTS） 传递；描述符的 name 字段携带通道地址随 SHM_DATA
    // 帧到达订阅端。
    icfg.enable_fd_channel = true;
#else
    // 同机按名 attach，无需 fd 通道（Win32 命名映射 / POSIX shm_open 均支持）。
    icfg.enable_fd_channel = false;
#endif
    icfg.allow_any_peer_uid    = cfg.allow_any_peer_uid;
    icfg.name_prefix           = cfg.name_prefix;
    icfg.enable_qnx_typed_mem  = cfg.qnx_typed_memory.enabled;
    icfg.qnx_typed_mem_path    = cfg.qnx_typed_memory.device_path;
    icfg.pooled             = false;
#if defined( _WIN32 )
    inner_ = makeWin32Provider();
#elif YYMW_PLATFORM_QNX
    inner_ = makeQnxPosixProvider();
#elif defined( __ANDROID__ )
    inner_ = makeAshmemProvider();
#else
    inner_ = makePosixProvider();
#endif
    std::string err;
    if ( !inner_ || !inner_->init( icfg, &err ) )
    {
        inner_.reset();
        return false;
    }

    auto pooled               = std::make_shared<PooledProvider>( inner_ );
    ProviderConfig pcfg       = icfg;
    pcfg.pooled               = true;
    pcfg.pool_slot_size       = slot_size;
    pcfg.pool_slot_count      = slot_count;
    pcfg.pool_wait_ms         = cfg.pool_wait_ms;
    pcfg.pool_retire_grace_ms = cfg.pool_retire_grace_ms;
    if ( !pooled->init( pcfg, &err ) )
    {
        inner_.reset();
        return false;
    }
    pooled_ = std::move( pooled );

    inner_att_ =
#if defined( _WIN32 )
        makeWin32Attacher();
#elif YYMW_PLATFORM_QNX
        makeQnxPosixAttacher();
#elif defined( __ANDROID__ )
        makeAshmemAttacher();
#else
        makePosixAttacher();
#endif
    pooled_att_ = std::make_shared<PooledAttacher>( inner_att_ );
    return true;
}

void ShmPlane::shutdown()
{
    if ( pooled_ )
    {
        pooled_->shutdown();
    }
    pooled_.reset();
    pooled_att_.reset();
    inner_.reset();
    inner_att_.reset();
}

yyshm::SegmentPtr ShmPlane::attach( const yyshm::Descriptor& desc )
{
    if ( !pooled_att_ )
    {
        noteAttachFail();
        return nullptr;
    }
    yyshm::AttachOptions opts;
    opts.allow_name = true;
    // Android(ashmem/memfd)：必须经 fd 通道 attach（地址在 desc.name，随
    // SHM_DATA 帧到达）；POSIX 按名 attach 不受 allow_fd 影响。
    // 与旧 yymw 安卓已验证路径一致（fd_channel_address 来自描述符）。
    opts.allow_fd  = true;
    opts.read_only = true;
    std::string err;
    auto seg = pooled_att_->attach( desc, opts, &err );
    if ( !seg )
    {
        noteAttachFail();
    }
    return seg;
}

std::string ShmPlane::serializeDesc( const yyshm::Descriptor& d )
{
    std::string s;
    putU16le( s, d.magic & 0xFFFF );
    putU16le( s, static_cast<std::uint16_t>( d.magic >> 16 ) );
    putU16le( s, d.version );
    putU16le( s, d.flags );
    putU32le( s, d.protocol );
    putU32le( s, d.header_size );
    putU64le( s, d.segment_lo );
    putU64le( s, d.segment_hi );
    putU64le( s, d.generation );
    putU64le( s, d.offset );
    putU64le( s, d.length );
    putU32le( s, d.chunk_index );
    putU32le( s, static_cast<std::uint32_t>( d.owner_pid ) );
    putU64le( s, d.chunk_generation );
    putU64le( s, d.address );
    putU64le( s, d.event_id );
    putU32le( s, d.payload_crc32 );
    putU32le( s, d.name_len );
    s.append( d.name,
              d.name_len <= yyshm::Descriptor::kNameMax ? d.name_len : 0 );
    return s;
}

bool ShmPlane::deserializeDesc( const std::string& s, yyshm::Descriptor& out )
{
    // 头部固定字节数：magic(2+2) + version(2) + flags(2) + protocol(4) +
    // header_size(4)
    //   + segment_lo/hi/generation/offset/length(5×8) + chunk_index(4) +
    //   owner_pid(4)
    //   + chunk_generation(8) + address(8) + event_id(8) + payload_crc32(4) +
    //   name_len(4) = 96
    constexpr std::size_t kFixed =
        2 + 2 + 2 + 2 + 4 + 4 + 8 + 8 + 8 + 8 + 8 + 4 + 4 + 8 + 8 + 8 + 4 + 4;
    if ( s.size() < kFixed )
    {
        return false;
    }
    std::size_t o = 0;
    const char* p = s.data();
    out.magic =
        static_cast<std::uint32_t>( getU16le( p + o ) )
        | ( static_cast<std::uint32_t>( getU16le( p + o + 2 ) ) << 16 );
    o += 4;
    out.version = getU16le( p + o );
    o += 2;
    out.flags = getU16le( p + o );
    o += 2;
    out.protocol = getU32le( p + o );
    o += 4;
    out.header_size = getU32le( p + o );
    o += 4;
    out.segment_lo = getU64le( p + o );
    o += 8;
    out.segment_hi = getU64le( p + o );
    o += 8;
    out.generation = getU64le( p + o );
    o += 8;
    out.offset = getU64le( p + o );
    o += 8;
    out.length = getU64le( p + o );
    o += 8;
    out.chunk_index = getU32le( p + o );
    o += 4;
    out.owner_pid = static_cast<std::int32_t>( getU32le( p + o ) );
    o += 4;
    out.chunk_generation = getU64le( p + o );
    o += 8;
    out.address = getU64le( p + o );
    o += 8;
    out.event_id = getU64le( p + o );
    o += 8;
    out.payload_crc32 = getU32le( p + o );
    o += 4;
    out.name_len = getU32le( p + o );
    o += 4;
    if ( out.name_len > yyshm::Descriptor::kNameMax
         || o + out.name_len > s.size() )
    {
        return false;
    }
    std::memset( out.name, 0, sizeof( out.name ) );
    if ( out.name_len )
    {
        std::memcpy( out.name, p + o, out.name_len );
    }
    return out.validate();
}

}  // namespace core
}  // namespace yymw
