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

std::uint64_t Router::nextSeq()
{
    return out_seq_.fetch_add( 1, std::memory_order_relaxed ) + 1;
}

void Router::notePublished( const std::string& topic )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].published += 1;
}

void Router::noteReceived( const std::string& topic, std::size_t n )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].received += static_cast<std::uint64_t>( n );
}

void Router::noteDropped( const std::string& topic, std::size_t n )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].dropped += static_cast<std::uint64_t>( n );
}

void Router::noteDedup( const std::string& topic )
{
    std::lock_guard<std::mutex> lk( ts_m_ );
    ts_[ topic ].dedup_dropped += 1;
}

void Router::noteShmPublished( const std::string& topic )
{
    notePublished( topic );
}

std::vector<TopicStats> Router::topicStats() const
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

bool Router::routePublish( const std::string& topic,
                            const void* data,
                            std::size_t size )
{
    return routePublish( topic, data, size, PubScope::All );
}

bool Router::routePublish( const std::string& topic,
                            const void* data,
                            std::size_t size,
                            PubScope scope )
{
    const std::uint64_t seq = nextSeq();
    notePublished( topic );

    const bool want_inproc = hasScope( scope, PubScope::InProc );

    // 1) 本机订阅者直接投递（同进程，不经网络）；InProc 位关闭时跳过。
    auto locals = reg_.matchLocal( topic );
    if ( want_inproc )
    {
        for ( auto& sub : locals )
        {
            if ( !sub || !sub->handler || sub->remote_only )
            {
                continue;
            }
            Message msg = Message::makeCopy(
                data, size, topic, seq, topic, ctx_.uuid_hex, "inproc", seq );
            auto handler = sub->handler;
            exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
            delivered_.fetch_add( 1, std::memory_order_relaxed );
        }
        if ( !locals.empty() )
        {
            noteReceived( topic, 1 );
        }
    }

    // 2) 远端订阅者：一次编码，逐对端按生效通道发送（DESIGN §5.4/§5.5）。
    //    Host 位关闭时跳过同机对端，Remote 位关闭时跳过异机对端（按
    //    pick_local_ 分类；无分类回调且两类对端要求不同时保守不发送）。
    const bool want_host   = hasScope( scope, PubScope::Host );
    const bool want_remote = hasScope( scope, PubScope::Remote );
    if ( !want_host && !want_remote )
    {
        return true;
    }
    auto peers = reg_.peersMatching( topic );
    if ( !peers.empty() )
    {
        const bool can_classify = static_cast<bool>( pick_local_ );
        if ( !can_classify && ( want_host != want_remote ) )
        {
            // 无同机/异机对端分类依据：仅当两类都允许时才发送（保守策略，
            // 与旧行为一致）；只允许一类时无法区分，放弃发送避免越界。
            return true;
        }
        Frame f;
        f.type            = MSG_DATA;
        f.seq             = seq;
        f.topic           = topic;
        f.payload         = encodeDataPayload( ctx_.uuid_hex, data, size );
        std::string bytes = encodeFrame( f );
        // 生效 QoS：BestEffort 优先走次级数据报通道，否则/不可达回退可靠通道。
        const bool best_effort =
            qos_
            && qos_->resolve( topic ).reliability == Reliability::BestEffort;
        for ( auto& peer : peers )
        {
            const bool is_local_peer =
                pick_local_ ? pick_local_( peer ) : false;
            if ( can_classify && ( is_local_peer ? !want_host
                                                  : !want_remote ) )
            {
                continue;  // scope 位过滤：同机对端需 Host 位、异机需 Remote 位
            }
            bool ok = false;
            if ( best_effort && dgram_ )
            {
                ok = dgram_->sendToNode( peer, bytes );
                if ( ok )
                {
                    sent_dgram_.fetch_add( 1, std::memory_order_relaxed );
                }
            }
            // 同机对端优先走 UDS 通道（DESIGN §6.2），失败回退可靠通道 TCP。
            if ( !ok && local_ && pick_local_ && pick_local_( peer ) )
            {
                ok = local_->sendToNode( peer, bytes );
            }
            if ( !ok )
            {
                ok = net_.sendToNode( peer, bytes );
            }
            if ( ok )
            {
                sent_remote_.fetch_add( 1, std::memory_order_relaxed );
            }
            else
            {
                noteDropped( topic,
                              1 );  // 发送失败计入逐主题丢帧（DESIGN §13.2）
            }
        }
    }
    return true;
}

void Router::onData( const std::string& from_node,
                      const Frame& f,
                      const char* transport_tag )
{
    std::string src;
    std::string body;
    if ( !splitDataPayload( f.payload, src, body ) )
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
        noteDedup( f.topic );
        return;
    }

    // router 数据接收入钩子（去重后、本机投递前；含本机无匹配订阅的情况，
    // DESIGN §18 relay 扇出/历史回看）
    if ( ingest_ )
    {
        ingest_( from_node, src, f, body );
    }

    auto locals = reg_.matchLocal( f.topic );
    if ( locals.empty() )
    {
        return;
    }
    noteReceived( f.topic, 1 );
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler )
        {
            continue;
        }
        Message msg  = Message::makeCopy( body.data(),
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

void Router::deliverShm( const std::string& src,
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
        noteDedup( topic );
        return;
    }
    auto locals = reg_.matchLocal( topic );
    if ( locals.empty() )
    {
        return;
    }
    noteReceived( topic, 1 );
    const std::size_t len = seg->size();
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler )
        {
            continue;
        }
        // 同一 attach 引用在各 Message 拷贝间共享，最后一个销毁时释放（引用随
        // Message 生命周期）。
        Message msg = Message::makeShm(
            seg, 0, len, topic, seq, topic, src, "shm", seq );
        auto handler = sub->handler;
        exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
        delivered_.fetch_add( 1, std::memory_order_relaxed );
    }
}

void Router::deliverShmLocal( const std::string& topic,
                                const yyshm::SegmentPtr& seg,
                                const std::string& src_uuid,
                                std::uint64_t seq )
{
    if ( !seg )
    {
        return;
    }
    auto locals = reg_.matchLocal( topic );
    if ( locals.empty() )
    {
        return;
    }
    noteReceived( topic, 1 );
    const std::size_t len = seg->size();
    for ( auto& sub : locals )
    {
        if ( !sub || !sub->handler || sub->remote_only )
        {
            continue;
        }
        Message msg = Message::makeShm(
            seg, 0, len, topic, seq, topic, src_uuid, "shm", seq );
        auto handler = sub->handler;
        exec_.post( sub->lane, [ handler, msg ] { handler( msg ); } );
        delivered_.fetch_add( 1, std::memory_order_relaxed );
    }
}

}  // namespace core
}  // namespace yymw
