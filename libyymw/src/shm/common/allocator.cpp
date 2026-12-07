/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   通用基类：管理数据区、块头、live_bytes
 * @file    allocator.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yyshm/allocator.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace yyshm {
namespace {

constexpr std::uint32_t kClassCount =
    static_cast<std::uint32_t>( kSizeClassCount );
constexpr std::size_t kPreambleSize =
    ( kClassCount * sizeof( std::atomic<std::uint32_t> ) + 63 )
    & ~std::size_t( 63 );
constexpr std::size_t kChunkHeaderSize = 16;
constexpr std::uint32_t kFreeSentinel  = 0xFFFFFFFFu;

/// 每个块前的 16 字节头
struct ChunkHeader
{
    std::uint32_t size      = 0;  ///< 载荷大小（不含本头）
    std::uint32_t class_idx = 0;  ///< 大小档位
    std::uint32_t next      = kFreeSentinel;
    std::uint32_t flags     = 0;
};

static_assert( sizeof( ChunkHeader ) == kChunkHeaderSize );

inline std::size_t align_up( std::size_t v, std::size_t a ) noexcept
{
    return a == 0 ? v : ( ( v + a - 1 ) / a ) * a;
}

inline std::uint32_t class_for( std::size_t size ) noexcept
{
    for ( std::uint32_t i = 0; i < kClassCount; ++i )
    {
        if ( size <= kSizeClasses[ i ] )
        {
            return i;
        }
    }
    return kClassCount;  // 超出最大档位，按原尺寸分配
}

/************************************************************************
 * @brief   通用基类：管理数据区、块头、live_bytes
 * **********************************************************************
 * @remarks
 ************************************************************************/
class AllocatorBase
{
public:
    bool init( ShmHeader* header, void* data_area, std::size_t data_size )
    {
        if ( header == nullptr || data_area == nullptr
             || data_size <= kPreambleSize )
        {
            return false;
        }
        header_    = header;
        data_area_ = static_cast<std::uint8_t*>( data_area );
        data_size_ = data_size;
        heap_      = data_area_ + kPreambleSize;
        heap_size_ = data_size_ - kPreambleSize;

        // 初始化 free list 头
        for ( std::uint32_t i = 0; i < kClassCount; ++i )
        {
            auto* head =
                reinterpret_cast<std::atomic<std::uint32_t>*>( data_area_ ) + i;
            new ( head ) std::atomic<std::uint32_t>( kFreeSentinel );
        }

        header_->alloc_offset.store( 0, std::memory_order_relaxed );
        return true;
    }

    /// payload_offset 相对“数据区起点”(init 传入的 data_area)
    ChunkHeader* chunk_at( std::uint64_t payload_offset ) noexcept
    {
        return reinterpret_cast<ChunkHeader*>( data_area_ + payload_offset
                                               - kChunkHeaderSize );
    }

protected:
    std::atomic<std::uint32_t>* head( std::uint32_t cls ) noexcept
    {
        return reinterpret_cast<std::atomic<std::uint32_t>*>( data_area_ )
               + cls;
    }

    ShmHeader* header_       = nullptr;
    std::uint8_t* data_area_ = nullptr;
    std::uint8_t* heap_      = nullptr;
    std::size_t data_size_   = 0;
    std::size_t heap_size_   = 0;
};

/************************************************************************
 * @brief   Bump 分配器
 * **********************************************************************
 * @remarks
 ************************************************************************/
class BumpAllocator final
    : public Allocator
    , private AllocatorBase
{
public:
    bool init( ShmHeader* header,
               void* data_area,
               std::size_t data_size ) override
    {
        return AllocatorBase::init( header, data_area, data_size );
    }

    AllocResult allocate( std::size_t size, std::size_t alignment ) override
    {
        if ( size == 0 )
        {
            return {};
        }
        std::uint64_t cur =
            header_->alloc_offset.load( std::memory_order_relaxed );
        for ( ;; )
        {
            // chunk 头位于 payload 之前，先为头预留空间
            const std::uint64_t payload_heap = align_up(
                static_cast<std::size_t>( cur ) + kChunkHeaderSize, alignment );
            const std::uint64_t payload =
                kPreambleSize + payload_heap;  // 对外 offset 相对数据区
            const std::uint64_t next = payload_heap + size;
            if ( next > heap_size_ || next < payload_heap )
            {
                return {};
            }
            if ( header_->alloc_offset.compare_exchange_weak(
                     cur,
                     next,
                     std::memory_order_acq_rel,
                     std::memory_order_relaxed ) )
            {
                auto* h      = chunk_at( payload );
                h->size      = static_cast<std::uint32_t>( size );
                h->class_idx = class_for( size );
                h->next      = kFreeSentinel;
                h->flags     = 0;
                header_->live_bytes.fetch_add( size,
                                               std::memory_order_relaxed );
                return { true, payload, h->class_idx, size };
            }
        }
    }

    void deallocate( std::uint64_t offset, std::uint32_t ) override
    {
        if ( offset < kChunkHeaderSize )
        {
            return;
        }
        auto* h = chunk_at( offset );
        header_->live_bytes.fetch_sub( h->size, std::memory_order_relaxed );
    }

    std::size_t available() const override
    {
        const auto used =
            header_->alloc_offset.load( std::memory_order_relaxed );
        return used >= heap_size_ ? 0 : ( heap_size_ - used );
    }

    std::size_t live_bytes() const override
    {
        return header_->live_bytes.load( std::memory_order_relaxed );
    }

    bool reset() override
    {
        if ( header_->live_bytes.load( std::memory_order_acquire ) != 0 )
        {
            return false;
        }
        header_->alloc_offset.store( 0, std::memory_order_release );
        header_->generation.fetch_add( 1, std::memory_order_acq_rel );
        return true;
    }
};

/************************************************************************
 * @brief   固定档位 FreeList 分配器
 * **********************************************************************
 * @remarks
 * 简化实现：只回收“恰好档位大小”的块；非档位块按 Bump 方式分配，
 * 释放时只减 live_bytes，不回链。可满足大多数 RPC / 事件负载。
 ************************************************************************/
class FreeListAllocator final
    : public Allocator
    , private AllocatorBase
{
public:
    bool init( ShmHeader* header,
               void* data_area,
               std::size_t data_size ) override
    {
        return AllocatorBase::init( header, data_area, data_size );
    }

    AllocResult allocate( std::size_t size, std::size_t alignment ) override
    {
        if ( size == 0 )
        {
            return {};
        }
        const std::uint32_t cls = class_for( size );
        if ( cls < kClassCount )
        {
            if ( auto r = pop( cls ); r.ok )
            {
                return r;
            }
        }
        return bump_allocate( size, alignment, cls );
    }

    void deallocate( std::uint64_t offset, std::uint32_t chunk_index ) override
    {
        (void)chunk_index;
        if ( offset < kChunkHeaderSize )
        {
            return;
        }
        auto* h = chunk_at( offset );
        header_->live_bytes.fetch_sub( h->size, std::memory_order_relaxed );

        if ( h->class_idx < kClassCount
             && h->size == kSizeClasses[ h->class_idx ] )
        {
            push( h->class_idx, static_cast<std::uint32_t>( offset ) );
        }
    }

    std::size_t available() const override
    {
        const auto used =
            header_->alloc_offset.load( std::memory_order_relaxed );
        return used >= heap_size_ ? 0 : ( heap_size_ - used );
    }

    std::size_t live_bytes() const override
    {
        return header_->live_bytes.load( std::memory_order_relaxed );
    }

    bool reset() override
    {
        if ( header_->live_bytes.load( std::memory_order_acquire ) != 0 )
        {
            return false;
        }
        for ( std::uint32_t i = 0; i < kClassCount; ++i )
        {
            head( i )->store( kFreeSentinel, std::memory_order_release );
        }
        header_->alloc_offset.store( 0, std::memory_order_release );
        header_->generation.fetch_add( 1, std::memory_order_acq_rel );
        return true;
    }

private:
    AllocResult pop( std::uint32_t cls )
    {
        auto* h           = head( cls );
        std::uint32_t cur = h->load( std::memory_order_acquire );
        while ( cur != kFreeSentinel )
        {
            auto* chunk              = chunk_at( cur );
            const std::uint32_t next = chunk->next;
            if ( h->compare_exchange_weak( cur,
                                           next,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire ) )
            {
                chunk->next          = kFreeSentinel;
                const std::size_t sz = chunk->size;
                header_->live_bytes.fetch_add( sz, std::memory_order_relaxed );
                return { true, cur, cls, sz };
            }
        }
        return {};
    }

    void push( std::uint32_t cls, std::uint32_t payload_offset )
    {
        auto* h           = head( cls );
        auto* chunk       = chunk_at( payload_offset );
        std::uint32_t cur = h->load( std::memory_order_relaxed );
        do
        {
            chunk->next = cur;
        }
        while ( !h->compare_exchange_weak( cur,
                                           payload_offset,
                                           std::memory_order_acq_rel,
                                           std::memory_order_relaxed ) );
    }

    AllocResult bump_allocate( std::size_t size,
                               std::size_t alignment,
                               std::uint32_t cls )
    {
        const std::uint64_t cur =
            header_->alloc_offset.load( std::memory_order_relaxed );
        const std::uint64_t payload_heap = align_up(
            static_cast<std::size_t>( cur ) + kChunkHeaderSize, alignment );
        const std::uint64_t payload = kPreambleSize + payload_heap;
        const std::uint64_t next    = payload_heap + size;
        if ( next > heap_size_ || next < payload_heap )
        {
            return {};
        }
        header_->alloc_offset.store( next, std::memory_order_release );

        auto* h      = chunk_at( payload );
        h->size      = static_cast<std::uint32_t>( size );
        h->class_idx = cls < kClassCount ? cls : kClassCount;
        h->next      = kFreeSentinel;
        h->flags     = 0;
        header_->live_bytes.fetch_add( size, std::memory_order_relaxed );
        return { true, payload, h->class_idx, size };
    }
};

}  // namespace

std::unique_ptr<Allocator> make_allocator( AllocatorKind kind )
{
    switch ( kind )
    {
        case AllocatorKind::FreeList :
            return std::make_unique<FreeListAllocator>();
        case AllocatorKind::Bump :
        default :
            return std::make_unique<BumpAllocator>();
    }
}

}  // namespace yyshm
