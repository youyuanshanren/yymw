/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自研 core 后端：peer_send_queue.cpp
 * @file    peer_send_queue.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "peer_send_queue.h"

#include <algorithm>
#include <utility>

#include "../../pal/pal_time.h"

namespace yymw {
namespace core {
namespace {
std::int64_t clock_now( std::int64_t override_ms )
{
    return override_ms >= 0 ? override_ms
                            : static_cast<std::int64_t>( pal::now_ms() );
}
}  // namespace

bool PeerSendQueue::push( std::uint8_t priority,
                          std::string bytes,
                          std::uint32_t deadline_ms,
                          std::uint32_t lifespan_ms,
                          std::int64_t now_ms_override )
{
    Item it;
    it.priority    = priority > 9 ? 9 : priority;
    it.bytes       = std::move( bytes );
    it.deadline_ms = deadline_ms;
    it.lifespan_ms = lifespan_ms;

    std::unique_lock<std::mutex> lk( mu_ );
    const std::int64_t now = clock_now( now_ms_override );
    it.enqueue_ms          = now;

    if ( total_ >= cfg_.depth )
    {
        if ( cfg_.history == HistoryKind::KeepLast )
        {
            evict_oldest_locked();  // 丢最旧，腾位
        }
        else
        {
            // KeepAll
            if ( cfg_.block_on_full && running_ )
            {
                cv_space_.wait(
                    lk, [ this ] { return !running_ || total_ < cfg_.depth; } );
                if ( !running_ )
                {
                    ++dropped_depth_;
                    return false;
                }
            }
            else
            {
                ++dropped_depth_;  // 丢弃新帧
                return false;
            }
        }
    }

    if ( levels_.empty() )
    {
        levels_.resize( 10 );
    }
    levels_[ it.priority ].push_back( std::move( it ) );
    ++total_;
    ++enqueued_;
    cv_not_empty_.notify_one();
    return true;
}

bool PeerSendQueue::take_highest_locked( Item& out )
{
    for ( auto& q : levels_ )
    {
        if ( !q.empty() )
        {
            out = std::move( q.front() );
            q.pop_front();
            --total_;
            return true;
        }
    }
    return false;
}

void PeerSendQueue::evict_oldest_locked()
{
    if ( total_ == 0 )
    {
        return;
    }
    int best            = -1;
    std::int64_t oldest = 0;
    for ( int i = 0; i < static_cast<int>( levels_.size() ); ++i )
    {
        if ( levels_[ i ].empty() )
        {
            continue;
        }
        const std::int64_t t = levels_[ i ].front().enqueue_ms;
        if ( best < 0 || t < oldest )
        {
            oldest = t;
            best   = i;
        }
    }
    if ( best >= 0 )
    {
        levels_[ best ].pop_front();
        --total_;
        ++dropped_depth_;
    }
}

bool PeerSendQueue::drain_one( std::int64_t now_ms_override )
{
    Item it;
    {
        std::lock_guard<std::mutex> lk( mu_ );
        if ( !take_highest_locked( it ) )
        {
            return false;
        }
        cv_space_.notify_one();  // 腾出一个槽位
    }

    const std::int64_t now = clock_now( now_ms_override );
    const std::int64_t age = now - it.enqueue_ms;
    if ( it.deadline_ms > 0
         && age > static_cast<std::int64_t>( it.deadline_ms ) )
    {
        ++dropped_deadline_;
        return true;
    }
    if ( it.lifespan_ms > 0
         && age > static_cast<std::int64_t>( it.lifespan_ms ) )
    {
        ++dropped_lifespan_;
        return true;
    }
    const bool ok = send_ ? send_( it.bytes ) : false;
    if ( ok )
    {
        ++sent_;
    }
    else
    {
        ++failed_;
    }
    return true;
}

std::size_t PeerSendQueue::drain_available( std::int64_t now_ms_override )
{
    std::size_t n = 0;
    while ( drain_one( now_ms_override ) )
    {
        ++n;
    }
    return n;
}

void PeerSendQueue::start()
{
    std::lock_guard<std::mutex> lk( mu_ );
    if ( running_ || cfg_.manual )
    {
        return;
    }
    if ( levels_.empty() )
    {
        levels_.resize( 10 );
    }
    running_ = true;
    worker_  = std::thread(
        [ this ]
        {
            for ( ;; )
            {
                std::unique_lock<std::mutex> lk( mu_ );
                cv_not_empty_.wait(
                    lk, [ this ] { return !running_ || total_ > 0; } );
                if ( !running_ && total_ == 0 )
                {
                    return;
                }
                lk.unlock();
                drain_one();
            }
        } );
}

void PeerSendQueue::stop()
{
    {
        std::lock_guard<std::mutex> lk( mu_ );
        if ( !running_ )
        {
            return;
        }
        running_ = false;
    }
    cv_not_empty_.notify_all();
    cv_space_.notify_all();
    if ( worker_.joinable() )
    {
        worker_.join();
    }
}

std::size_t PeerSendQueue::size() const
{
    std::lock_guard<std::mutex> lk( mu_ );
    return total_;
}

PeerSendQueue::Stats PeerSendQueue::snapshot_stats() const
{
    Stats s;
    s.enqueued         = enqueued_.load();
    s.sent             = sent_.load();
    s.failed           = failed_.load();
    s.dropped_depth    = dropped_depth_.load();
    s.dropped_deadline = dropped_deadline_.load();
    s.dropped_lifespan = dropped_lifespan_.load();
    return s;
}

}  // namespace core
}  // namespace yymw
