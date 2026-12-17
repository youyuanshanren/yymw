/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   进程内类型化总线帧池（简化版）
 * @file    frame_pool.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 按类型复用的定长对象池：acquire<T>() 取可写对象，最后一个
 * shared_ptr 引用归零时自动归还槽位，避免算法热点链路高频分配。
 * 池满回退普通堆分配并计数，不阻塞也不丢帧。
 * 注意：本阶段仅提供 shared_ptr<T> 形态；侵入式 Frame<T> 零分配句柄
 * 留待后续扩展。
 ************************************************************************/

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "yymw/export.h"

namespace yymw {

/************************************************************************
 * @brief   帧池公共统计接口（类型擦除）
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 ************************************************************************/
class YYMW_API PoolCore
{
public:
    virtual ~PoolCore() = default;

    [[nodiscard]] virtual std::size_t capacity() const = 0;
    [[nodiscard]] virtual std::size_t slots() const    = 0;
    [[nodiscard]] virtual std::size_t inUse() const    = 0;
    [[nodiscard]] virtual std::uint64_t recycled() const = 0;
    [[nodiscard]] virtual std::uint64_t fallback() const = 0;
};

/************************************************************************
 * @brief   单类型对象池
 * @tparam  T 池化对象类型
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 槽位内存由池持有，引用释放时析构对象并归还槽位；池自身通过
 * shared_ptr 生命周期保活到最后一个外部对象释放为止。
 ************************************************************************/
template <class T>
class FramePool final : public PoolCore,
                        public std::enable_shared_from_this<FramePool<T>>
{
public:
    explicit FramePool( std::size_t capacity,
                        std::atomic<std::uint64_t>* fallback_sink = nullptr )
        : capacity_( capacity == 0 ? 1 : capacity )
        , fallback_sink_( fallback_sink )
    {
    }

    FramePool( const FramePool& )            = delete;
    FramePool& operator=( const FramePool& ) = delete;

    ~FramePool() override = default;

    template <class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args )
    {
        std::shared_ptr<Slot> slot;
        bool from_pool = false;
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            if ( !free_.empty() )
            {
                slot = free_.back();
                free_.pop_back();
                from_pool = true;
            }
            else if ( slots_.size() < capacity_ )
            {
                slot = std::make_shared<Slot>();
                slots_.push_back( slot );
                from_pool = true;
            }
        }
        if ( !from_pool )
        {
            fallback_.fetch_add( 1, std::memory_order_relaxed );
            if ( fallback_sink_ != nullptr )
            {
                fallback_sink_->fetch_add( 1, std::memory_order_relaxed );
            }
            return std::make_shared<T>( std::forward<Args>( args )... );
        }

        T* obj = nullptr;
        try
        {
            obj = ::new ( static_cast<void*>( slot->storage ) )
                T( std::forward<Args>( args )... );
        }
        catch ( ... )
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            free_.push_back( slot );
            throw;
        }
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            ++in_use_;
        }

        auto self = this->shared_from_this();
        return std::shared_ptr<T>(
            obj,
            [ self, slot ]( T* p )
            {
                self->release( slot, p );
            } );
    }

    [[nodiscard]] std::size_t capacity() const override { return capacity_; }
    [[nodiscard]] std::size_t slots() const override
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        return slots_.size();
    }
    [[nodiscard]] std::size_t inUse() const override
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        return in_use_;
    }
    [[nodiscard]] std::uint64_t recycled() const override
    {
        return recycled_.load( std::memory_order_relaxed );
    }
    [[nodiscard]] std::uint64_t fallback() const override
    {
        return fallback_.load( std::memory_order_relaxed );
    }

private:
    struct Slot
    {
        alignas( T ) unsigned char storage[ sizeof( T ) ];
    };

    void release( const std::shared_ptr<Slot>& slot, T* obj )
    {
        if ( obj != nullptr )
        {
            obj->~T();
        }
        recycled_.fetch_add( 1, std::memory_order_relaxed );
        std::lock_guard<std::mutex> lk( mutex_ );
        if ( in_use_ > 0 )
        {
            --in_use_;
        }
        free_.push_back( slot );
    }

    std::size_t capacity_ = 1;
    std::atomic<std::uint64_t>* fallback_sink_ = nullptr;

    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<Slot>> slots_;
    std::vector<std::shared_ptr<Slot>> free_;
    std::size_t in_use_ = 0;
    std::atomic<std::uint64_t> recycled_ { 0 };
    std::atomic<std::uint64_t> fallback_ { 0 };
};

}  // namespace yymw
