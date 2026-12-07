/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   1) 本机订阅者直接投递（同进程，不经网络）。
 * @file    router.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "router.h"

#include <memory>
#include <utility>
#include <vector>

#include "common.h"
#include "qos_scheduler.h"

namespace yymw {
namespace core {

Router::Router( NodeContext& ctx,
                TopicRegistry& reg,
                DedupWindow& dedup,
                CallbackExecutor& exec,
                ITransport& net )
    : ctx_( ctx )
    , reg_( reg )
    , dedup_( dedup )
    , exec_( exec )
    , net_( net )
{
}

std::uint64_t Router::next_seq()
{
    return out_seq_.fetch_add( 1, std::memory_order_relaxed ) + 1;
}

void Router::note_published( const std::string& topic )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].published += 1;
}

void Router::note_received( const std::string& topic, std::size_t n )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].received += static_cast<std::uint64_t>( n );
}

void Router::note_dropped( const std::string& topic, std::size_t n )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].dropped += static_cast<std::uint64_t>( n );
}

void Router::note_dedup( const std::string& topic )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].dedup_dropped += 1;
}

void Router::note_shm_published( const std::string& topic )
{
    note_published( topic );
}

std::vector<TopicStats> Router::topic_stats() const
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    std::vector<TopicStats> out;
    out.reserve( ts_.size() );
    for ( auto& kv : ts_ )
    {
        out.push_back( kv.second );
        out.back().topic = kv.first;  // map key 即主题名（value 内不重复存）
    }
    return out;
}

bool Router::route_publish( const std::string& topic,
                            const void* data,
                            std::size_t size )
{
    const std::uint64_t seq = next_seq();
    note_published( topic );

    // 1) 本机订阅者直接投递（同进程，不经网络）。
    auto locals = reg_.match_local( topic );
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler )
        {
            continue;
        }
        Message msg = Message::make_copy(
            data, size, topic, seq, topic, ctx_.uuid_hex, "inproc", seq );
        auto handler = sub->handler;
        exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
        delivered_.fetch_add( 1, std::memory_order_relaxed );
    }
    if ( !locals.empty() )
    {
        note_received( topic, 1 );
    }

    // 2) 远端订阅者：一次编码，逐对端按生效通道发送（DESIGN §5.4/§5.5）。
    auto peers = reg_.peers_matching( topic );
    if ( !peers.empty() )
    {
        Frame f;
        f.type            = MSG_DATA;
        f.seq             = seq;
        f.topic           = topic;
        f.payload         = encode_data_payload( ctx_.uuid_hex, data, size );
        std::string bytes = encode_frame( f );
        // 生效 QoS：BestEffort 优先走次级数据报通道，否则/不可达回退可靠通道。
        const bool best_effort =
            qos_
            && qos_->resolve( topic ).reliability == Reliability::BestEffort;
        for ( auto& peer : peers )
        {
            bool ok = false;
            if ( best_effort && dgram_ )
            {
                ok = dgram_->send_to_node( peer, bytes );
                if ( ok )
                {
                    sent_dgram_.fetch_add( 1, std::memory_order_relaxed );
                }
            }
            // 同机对端优先走 UDS 通道（DESIGN §6.2），失败回退可靠通道 TCP。
            if ( !ok && local_ && pick_local_ && pick_local_( peer ) )
            {
                ok = local_->send_to_node( peer, bytes );
            }
            if ( !ok )
            {
                ok = net_.send_to_node( peer, bytes );
            }
            if ( ok )
            {
                sent_remote_.fetch_add( 1, std::memory_order_relaxed );
            }
            else
            {
                note_dropped( topic,
                              1 );  // 发送失败计入逐主题丢帧（DESIGN §13.2）
            }
        }
    }
    return true;
}

void Router::on_data( const std::string& from_node,
                      const Frame& f,
                      const char* transport_tag )
{
    std::string src;
    std::string body;
    if ( !split_data_payload( f.payload, src, body ) )
    {
        YYMW_CORE_LOG( 2, "bad data payload from %s", from_node.c_str() );
        return;
    }
    if ( src.empty() )
    {
        src = from_node;
    }

    // 去重：(source_node, seq) 窗口内重复丢弃（DESIGN §5.4）。
    if ( dedup_.seen( src, f.seq ) )
    {
        dup_dropped_.fetch_add( 1, std::memory_order_relaxed );
        note_dedup( f.topic );
        return;
    }

    auto locals = reg_.match_local( f.topic );
    if ( locals.empty() )
    {
        return;
    }
    note_received( f.topic, 1 );
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler )
        {
            continue;
        }
        Message msg  = Message::make_copy( body.data(),
                                           body.size(),
                                           f.topic,
                                           f.seq,
                                           f.topic,
                                           src,
                                           transport_tag,
                                           f.seq );
        auto handler = sub->handler;
        exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
        delivered_.fetch_add( 1, std::memory_order_relaxed );
    }
}

void Router::deliver_shm( const std::string& src,
                          yyshm::SegmentPtr seg,
                          const std::string& topic,
                          std::uint64_t seq )
{
    if ( !seg )
    {
        return;
    }
    // 去重：(source_node, seq) 命中丢弃（多发时与拷贝回退路径不重复投递，DESIGN
    // §5.4）。
    if ( dedup_.seen( src, seq ) )
    {
        dup_dropped_.fetch_add( 1, std::memory_order_relaxed );
        note_dedup( topic );
        return;
    }
    auto locals = reg_.match_local( topic );
    if ( locals.empty() )
    {
        return;
    }
    note_received( topic, 1 );
    const std::size_t len = seg->size();
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler )
        {
            continue;
        }
        // 同一 attach 引用在各 Message 拷贝间共享，最后一个销毁时释放（引用随
        // Message 生命周期）。
        Message msg = Message::make_shm(
            seg, 0, len, topic, seq, false, topic, src, "shm", seq );
        auto handler = sub->handler;
        exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
        delivered_.fetch_add( 1, std::memory_order_relaxed );
    }
}

void Router::deliver_shm_local( const std::string& topic,
                                const yyshm::SegmentPtr& seg,
                                const std::string& src_uuid,
                                std::uint64_t seq )
{
    if ( !seg )
    {
        return;
    }
    auto locals = reg_.match_local( topic );
    if ( locals.empty() )
    {
        return;
    }
    note_received( topic, 1 );
    const std::size_t len = seg->size();
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler )
        {
            continue;
        }
        Message msg = Message::make_shm(
            seg, 0, len, topic, seq, false, topic, src_uuid, "shm", seq );
        auto handler = sub->handler;
        exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
        delivered_.fetch_add( 1, std::memory_order_relaxed );
    }
}

}  // namespace core
}  // namespace yymw
