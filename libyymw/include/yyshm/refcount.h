/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   段头 — 每个共享内存段的固定前缀
 * @file    refcount.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>

#include "yyshm/protocol.h"

namespace yyshm {

/************************************************************************
 * @brief   段头 — 每个共享内存段的固定前缀
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 只使用 lock-free 的 64/32 位原子，禁止放 pthread 互斥量。
 * 所有偏移量相对“数据区起点”，即 base + header_size。
 ************************************************************************/
struct alignas( 64 ) ShmHeader
{
    static constexpr std::uint32_t kMagic    = 0x5A53484Du;  // "YYSHM"
    static constexpr std::uint16_t kVersion  = 1;
    static constexpr std::size_t kHeaderSize = 256;
    static constexpr std::size_t kNameMax    = 96;

    std::uint32_t magic        = kMagic;
    std::uint16_t version      = kVersion;
    std::uint16_t header_size  = static_cast<std::uint16_t>( kHeaderSize );
    std::uint32_t protocol     = 0;
    std::uint32_t flags        = 0;
    std::uint64_t segment_size = 0;

    std::atomic<std::uint64_t> generation { 0 };
    std::atomic<std::uint64_t> refcount { 0 };
    std::atomic<std::uint32_t> state { 0 };

    std::uint64_t owner_pid = 0;
    std::uint64_t owner_uid = 0;
    std::atomic<std::uint64_t> alloc_offset { 0 };
    std::atomic<std::uint64_t> live_bytes { 0 };
    std::atomic<std::uint32_t> free_head { 0xFFFFFFFFu };
    std::uint32_t chunk_count = 0;
    std::uint32_t chunk_unit  = 64;  ///< 分配对齐粒度
    std::uint32_t reserved0   = 0;

    char name[ kNameMax ]       = {};
    std::uint8_t reserved[ 32 ] = {};
};

/************************************************************************
 * @brief   段状态
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
enum class SegmentState : std::uint32_t
{
    Active   = 1,
    Draining = 2,
    Dead     = 3,
};

static_assert( std::atomic<std::uint64_t>::is_always_lock_free,
               "cross-process refcount requires lock-free 64-bit atomics" );
static_assert( std::atomic<std::uint32_t>::is_always_lock_free,
               "cross-process state requires lock-free 32-bit atomics" );
static_assert( sizeof( ShmHeader ) <= ShmHeader::kHeaderSize + 64,
               "ShmHeader layout exceeds reserved space" );

/************************************************************************
 * @brief   计算段头之后的数据区大小
 * @param   h 段头引用
 * @return  数据区字节数，segment_size 不大于 header_size 时为 0
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::size_t data_area_size( const ShmHeader& h ) noexcept
{
    return h.segment_size > h.header_size ? ( h.segment_size - h.header_size )
                                          : 0;
}

/************************************************************************
 * @brief   初始化段头，由创建者在 mmap 之后调用
 * @param   h 待初始化的段头指针
 * @param   protocol 段使用的协议
 * @param   segment_size 整个段的字节大小
 * @param   generation 初始代次
 * @param   name 段名称，超长时截断到 kNameMax-1 个字符
 * @param   owner_pid 创建者进程 PID
 * @param   owner_uid 创建者用户 UID
 * **********************************************************************
 * @remarks
 * 使用 placement new 构造 ShmHeader，设置 magic、version、header_size
 * refcount 置 1、state 置 Active、alloc_offset 与 live_bytes 清零、free_head
 * 置 0xFFFFFFFF
 * 段头只使用 lock-free 原子；所有偏移量相对数据区起点 base + header_size
 ************************************************************************/
inline void init_header( ShmHeader* h,
                         Protocol protocol,
                         std::size_t segment_size,
                         std::uint64_t generation,
                         const std::string& name,
                         std::uint64_t owner_pid,
                         std::uint64_t owner_uid ) noexcept
{
    new ( h ) ShmHeader();

    h->magic        = ShmHeader::kMagic;
    h->version      = ShmHeader::kVersion;
    h->header_size  = static_cast<std::uint16_t>( ShmHeader::kHeaderSize );
    h->protocol     = static_cast<std::uint32_t>( protocol );
    h->flags        = 0;
    h->segment_size = segment_size;
    h->generation.store( generation, std::memory_order_relaxed );
    h->refcount.store( 1, std::memory_order_relaxed );
    h->state.store( static_cast<std::uint32_t>( SegmentState::Active ),
                    std::memory_order_relaxed );
    h->owner_pid = owner_pid;
    h->owner_uid = owner_uid;
    h->alloc_offset.store( 0, std::memory_order_relaxed );
    h->live_bytes.store( 0, std::memory_order_relaxed );
    h->free_head.store( 0xFFFFFFFFu, std::memory_order_relaxed );
    h->chunk_count = 0;
    h->chunk_unit  = 64;

    const std::size_t n = name.size() < ( ShmHeader::kNameMax - 1 )
                              ? name.size()
                              : ( ShmHeader::kNameMax - 1 );
    std::memset( h->name, 0, sizeof( h->name ) );
    std::memcpy( h->name, name.data(), n );
}

/************************************************************************
 * @brief   校验段头是否合法且协议匹配
 * @param   h 待校验的段头指针，可为空
 * @param   expected_protocol 期望的协议
 * @param   err 失败时写入错误信息的字符串，可为空，默认 nullptr
 * @return  段头有效、协议匹配且未处于 Dead 状态时返回 true
 * **********************************************************************
 * @remarks
 * 依次校验 h 非空、magic、version、header_size、protocol 以及 state 不为 Dead
 * 校验失败时通过 err 返回如 null header、bad magic、protocol mismatch
 * segment is dead 等原因
 ************************************************************************/
inline bool validate_header( const ShmHeader* h,
                             Protocol expected_protocol,
                             std::string* err = nullptr ) noexcept
{
    if ( h == nullptr )
    {
        if ( err )
        {
            *err = "shm: null header";
        }
        return false;
    }
    if ( h->magic != ShmHeader::kMagic )
    {
        if ( err )
        {
            *err = "shm: bad magic";
        }
        return false;
    }
    if ( h->version != ShmHeader::kVersion )
    {
        if ( err )
        {
            *err = "shm: bad version";
        }
        return false;
    }
    if ( h->header_size != ShmHeader::kHeaderSize )
    {
        if ( err )
        {
            *err = "shm: bad header size";
        }
        return false;
    }
    if ( h->protocol != static_cast<std::uint32_t>( expected_protocol ) )
    {
        if ( err )
        {
            *err = "shm: protocol mismatch";
        }
        return false;
    }
    const auto st =
        static_cast<SegmentState>( h->state.load( std::memory_order_acquire ) );
    if ( st == SegmentState::Dead )
    {
        if ( err )
        {
            *err = "shm: segment is dead";
        }
        return false;
    }
    return true;
}

/************************************************************************
 * @brief   增加段头的引用计数
 * @param   h 段头指针
 * @return  增加后的引用计数；段已归零或失效时返回 0
 * **********************************************************************
 * @remarks
 * 通过 CAS 递增，检测到当前计数为 0 时不增加
 ************************************************************************/
inline std::uint64_t retain( ShmHeader* h ) noexcept
{
    std::uint64_t cur = h->refcount.load( std::memory_order_relaxed );
    while ( cur != 0 )
    {
        if ( h->refcount.compare_exchange_weak( cur,
                                                cur + 1,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed ) )
        {
            return cur + 1;
        }
    }
    return 0;
}

/************************************************************************
 * @brief   减少段头的引用计数
 * @param   h 段头指针
 * @return  减少后的引用计数，返回 0 表示调用者是最后一个持有者
 * **********************************************************************
 * @remarks
 * 通过 fetch_sub 递减，原值已为 0 时直接返回 0
 ************************************************************************/
inline std::uint64_t release( ShmHeader* h ) noexcept
{
    const std::uint64_t prev =
        h->refcount.fetch_sub( 1, std::memory_order_acq_rel );
    return prev == 0 ? 0 : ( prev - 1 );
}

/************************************************************************
 * @brief   标记段进入 DRAINING 状态，不再接受新的 attach
 * @param   h 段头指针
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void mark_draining( ShmHeader* h ) noexcept
{
    h->state.store( static_cast<std::uint32_t>( SegmentState::Draining ),
                    std::memory_order_release );
}

/************************************************************************
 * @brief   将段标记为死亡状态
 * @param   h 段头指针
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline void mark_dead( ShmHeader* h ) noexcept
{
    h->state.store( static_cast<std::uint32_t>( SegmentState::Dead ),
                    std::memory_order_release );
}

}  // namespace yyshm
