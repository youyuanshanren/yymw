/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   定时器小顶堆：单事件循环的统一定时源（keepalive 探测、拨号
 *          退避重试、peer_timeout 判死、连接超时均由此驱动）
 * @file    timer_heap.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-10
 * **********************************************************************
 * @remarks
 * 仅事件循环线程访问，无锁。回调经 expire() 移出堆后由调用方执行，
 * 回调内可安全 add 新定时器（如拨号退避重排）。同刻到期按登记序 FIFO。
 ************************************************************************/

#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace yymw {
namespace core {

/************************************************************************
 * @brief   定时器小顶堆（到期时刻升序，同刻按登记序）
 * @date    2026-12-10
 * **********************************************************************
 * @remarks
 ************************************************************************/
class TimerHeap
{
public:
    using Callback = std::function<void()>;

    /************************************************************************
     * @brief   登记一个定时器
     * @param   expire_ms 到期时刻（单调毫秒时间戳）
     * @param   cb 到期回调
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void add( std::int64_t expire_ms, Callback cb )
    {
        heap_.push_back( Item { expire_ms, seq_++, std::move( cb ) } );
        std::push_heap( heap_.begin(), heap_.end(), Cmp {} );
    }

    /************************************************************************
     * @brief   查询距最近一个定时器到期的等待时长
     * @param   now 当前单调毫秒时间戳
     * @param   cap 空堆时的返回值（兜底 tick 上限）
     * @return  0 表示已有到期项；否则为 [1, cap] 内的等待毫秒数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] int nextTimeoutMs( std::int64_t now, int cap ) const
    {
        if ( heap_.empty() )
        {
            return cap;
        }
        const std::int64_t top = heap_.front().expire_ms;
        if ( top <= now )
        {
            return 0;
        }
        const std::int64_t d = top - now;
        return d > static_cast<std::int64_t>( cap ) ? cap
                                                    : static_cast<int>( d );
    }

    /************************************************************************
     * @brief   取出全部到期定时器的回调（移出堆；由调用方执行）
     * @param   now 当前单调毫秒时间戳
     * @param   out 到期回调输出（按到期序）
     * **********************************************************************
     * @remarks
     * 回调内可 add 新定时器：项已先全部移出，无迭代失效问题。
     ************************************************************************/
    void expire( std::int64_t now, std::vector<Callback>& out )
    {
        while ( !heap_.empty() && heap_.front().expire_ms <= now )
        {
            std::pop_heap( heap_.begin(), heap_.end(), Cmp {} );
            out.push_back( std::move( heap_.back().cb ) );
            heap_.pop_back();
        }
    }

    /************************************************************************
     * @brief   清空全部定时器
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void clear() { heap_.clear(); }

    /************************************************************************
     * @brief   查询堆内定时器数量
     * @return  定时器数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::size_t size() const { return heap_.size(); }

private:
    /************************************************************************
     * @brief   堆内定时器记录
     * @date    2026-12-10
     * **********************************************************************
     * @remarks
     ************************************************************************/
    struct Item
    {
        std::int64_t expire_ms;  ///< 到期时刻
        std::uint64_t seq;       ///< 登记序（同刻 FIFO 保证）
        Callback cb;             ///< 到期回调
    };

    // 小顶比较器：到期时刻升序，同刻按 seq 升序
    struct Cmp
    {
        bool operator()( const Item& a, const Item& b ) const
        {
            if ( a.expire_ms != b.expire_ms )
            {
                return a.expire_ms > b.expire_ms;
            }
            return a.seq > b.seq;
        }
    };

    std::vector<Item> heap_;
    std::uint64_t seq_ = 0;
};

}  // namespace core
}  // namespace yymw
