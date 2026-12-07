/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   每对端有界发送队列（DESIGN §5.5）：10 级优先级 + 同级 FIFO、depth
 * 有界、
 * @file    peer_send_queue.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 每对端有界发送队列（DESIGN §5.5）：10 级优先级 + 同级 FIFO、depth 有界、
// deadline（入队超期未发出丢弃并计数）、lifespan（存活期过期不再投递）、
// KeepLast（满则丢最旧）/ KeepAll（满则阻塞或返回失败）策略。
//
// 队列可运行自带写线程（start），或以手动模式由测试/上层调用 drain_one()
// 逐条处理（确定性、无时钟抖动）。丢帧策略只影响缓冲，不影响发送语义。
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yymw/qos.h"

namespace yymw {
namespace core {

class PeerSendQueue
{
public:
    /// 实际写出函数：返回 true=成功发出，false=传输失败（计 failed，不重排）。
    using SendFn = std::function<bool( const std::string& )>;

    struct Config
    {
        std::size_t depth   = 64;  ///< 队列总深度（0 视为 1）
        HistoryKind history = HistoryKind::KeepLast;
        bool block_on_full =
            false;            ///< KeepAll 且满时：true 阻塞，false 丢弃新帧
        bool manual = false;  ///< true=不启写线程，由 drain_one 手动驱动
    };

    struct Stats
    {
        std::uint64_t enqueued = 0;
        std::uint64_t sent     = 0;
        std::uint64_t failed   = 0;
        std::uint64_t dropped_depth =
            0;  ///< 队列满丢弃（KeepLast 丢旧 / KeepAll 丢新）
        std::uint64_t dropped_deadline = 0;
        std::uint64_t dropped_lifespan = 0;
    };

    PeerSendQueue() = default;

    PeerSendQueue( SendFn send, Config cfg )
        : send_( std::move( send ) )
        , cfg_( cfg )
    {
        if ( cfg_.depth == 0 )
        {
            cfg_.depth = 1;
        }
    }

    ~PeerSendQueue() { stop(); }

    PeerSendQueue( const PeerSendQueue& )            = delete;
    PeerSendQueue& operator=( const PeerSendQueue& ) = delete;

    void set_send_fn( SendFn fn ) { send_ = std::move( fn ); }

    /// 入队一帧。返回 false 表示被丢弃（KeepAll 满且不阻塞）。
    /// now_ms_override<0 时用真实单调时钟；测试可注入虚拟时钟。
    bool push( std::uint8_t priority,
               std::string bytes,
               std::uint32_t deadline_ms,
               std::uint32_t lifespan_ms,
               std::int64_t now_ms_override = -1 );

    void start();
    void stop();

    /// 手动/写线程共用：取一条最高优先级帧并按策略处理（发送或丢弃）。
    /// 返回 true 表示处理了一条；false 表示队列空。
    bool drain_one( std::int64_t now_ms_override = -1 );

    /// 一次尽量排空（写线程用；带等待）。返回本轮处理条数。
    std::size_t drain_available( std::int64_t now_ms_override = -1 );

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] Stats snapshot_stats() const;

private:
    struct Item
    {
        std::uint8_t priority     = 5;
        std::int64_t enqueue_ms   = 0;
        std::uint32_t deadline_ms = 0;
        std::uint32_t lifespan_ms = 0;
        std::string bytes;
    };

    // 内部（需持锁）
    bool take_highest_locked( Item& out );  // 取全局最高优先级、同级最早
    void evict_oldest_locked();             // KeepLast：丢全局最旧一条

    Config cfg_;
    SendFn send_;

    mutable std::mutex mu_;
    std::condition_variable cv_not_empty_;
    std::condition_variable cv_space_;
    std::vector<std::deque<Item>> levels_;  // 10 级
    std::size_t total_ = 0;
    bool running_      = false;
    std::thread worker_;

    std::atomic<std::uint64_t> enqueued_ { 0 };
    std::atomic<std::uint64_t> sent_ { 0 };
    std::atomic<std::uint64_t> failed_ { 0 };
    std::atomic<std::uint64_t> dropped_depth_ { 0 };
    std::atomic<std::uint64_t> dropped_deadline_ { 0 };
    std::atomic<std::uint64_t> dropped_lifespan_ { 0 };
};

}  // namespace core
}  // namespace yymw
