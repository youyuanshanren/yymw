/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   topic 级规则：命中第一条即生效（配置顺序即优先级）
 * @file    qos_scheduler.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "qos_scheduler.h"

#include <utility>

#include "topic_matcher.h"

namespace yymw {
namespace core {

QosConfig QosScheduler::resolve( const std::string& topic,
                                 const QosOverride* override_ ) const
{
    QosConfig r = default_;
    // topic 级规则：命中第一条即生效（配置顺序即优先级）
    for ( const auto& rule : rules_ )
    {
        if ( !TopicMatcher::matches( rule.pattern, topic ) )
        {
            continue;
        }
        if ( rule.has_reliability )
        {
            r.reliability = rule.reliability;
        }
        if ( rule.depth > 0 )
        {
            r.depth = rule.depth;
        }
        r.priority    = rule.priority > 9 ? 9 : rule.priority;
        r.deadline_ms = rule.deadline_ms;
        break;
    }
    // 单次发布覆盖
    if ( override_ != nullptr )
    {
        if ( override_->has_reliability )
        {
            r.reliability = override_->reliability;
        }
        if ( override_->has_priority )
        {
            r.priority = override_->priority > 9 ? 9 : override_->priority;
        }
        if ( override_->has_deadline )
        {
            r.deadline_ms = override_->deadline_ms;
        }
    }
    return r;
}

void QosScheduler::attach_peer( const std::string& node_id, ITransport* t )
{
    std::lock_guard<std::mutex> lk( mu_ );
    if ( peers_.count( node_id ) )
    {
        return;  // 已存在，保持原队列（避免重复建线程）
    }
    PeerSendQueue::Config qc;
    qc.depth         = default_.depth ? default_.depth : 1;
    qc.history       = default_.history;
    qc.block_on_full = default_.block_on_full;
    qc.manual        = manual_peers_;

    ITransport* transport    = t;
    std::string id           = node_id;
    PeerSendQueue::SendFn fn = [ transport, id ]( const std::string& bytes )
    { return transport && transport->send_to_node( id, bytes ); };
    auto q = std::make_unique<PeerSendQueue>( std::move( fn ), qc );
    if ( !manual_peers_ )
    {
        q->start();
    }
    peers_.emplace( node_id, Peer { std::move( q ) } );
}

void QosScheduler::detach_peer( const std::string& node_id )
{
    std::lock_guard<std::mutex> lk( mu_ );
    auto it = peers_.find( node_id );
    if ( it == peers_.end() )
    {
        return;
    }
    if ( it->second.queue )
    {
        it->second.queue->stop();
    }
    peers_.erase( it );
}

bool QosScheduler::has_peer( const std::string& node_id ) const
{
    std::lock_guard<std::mutex> lk( mu_ );
    return peers_.count( node_id ) > 0;
}

std::size_t QosScheduler::pending_total() const
{
    std::lock_guard<std::mutex> lk( mu_ );
    std::size_t n = 0;
    for ( auto& kv : peers_ )
    {
        if ( kv.second.queue )
        {
            n += kv.second.queue->size();
        }
    }
    return n;
}

bool QosScheduler::enqueue( const std::string& node_id,
                            const std::string& topic,
                            const std::string& frame_bytes,
                            const QosOverride* override_ )
{
    PeerSendQueue* q = nullptr;
    QosConfig eff    = resolve( topic, override_ );
    {
        std::lock_guard<std::mutex> lk( mu_ );
        auto it = peers_.find( node_id );
        if ( it == peers_.end() )
        {
            ++dropped_no_peer_;
            return false;
        }
        q = it->second.queue.get();
    }
    return q->push(
        eff.priority, frame_bytes, eff.deadline_ms, eff.lifespan_ms );
}

bool QosScheduler::drain_peer_one( const std::string& node_id,
                                   std::int64_t now_override )
{
    PeerSendQueue* q = nullptr;
    {
        std::lock_guard<std::mutex> lk( mu_ );
        auto it = peers_.find( node_id );
        if ( it == peers_.end() )
        {
            return false;
        }
        q = it->second.queue.get();
    }
    return q->drain_one( now_override );
}

void QosScheduler::shutdown()
{
    std::lock_guard<std::mutex> lk( mu_ );
    for ( auto& kv : peers_ )
    {
        if ( kv.second.queue )
        {
            kv.second.queue->stop();
        }
    }
    peers_.clear();
}

QosScheduler::Stats QosScheduler::snapshot_stats() const
{
    std::lock_guard<std::mutex> lk( mu_ );
    Stats s;
    for ( const auto& kv : peers_ )
    {
        if ( !kv.second.queue )
        {
            continue;
        }
        auto ps = kv.second.queue->snapshot_stats();
        s.enqueued += ps.enqueued;
        s.sent += ps.sent;
        s.failed += ps.failed;
        s.dropped_depth += ps.dropped_depth;
        s.dropped_deadline += ps.dropped_deadline;
        s.dropped_lifespan += ps.dropped_lifespan;
    }
    s.dropped_no_peer = dropped_no_peer_;
    return s;
}

}  // namespace core
}  // namespace yymw
