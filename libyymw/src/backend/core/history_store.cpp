/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   内存环形历史回看缓存实现（DESIGN §18.4）
 * @file    history_store.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "history_store.h"

#include <algorithm>

#include "yymw/chunk_reassembler.h"

namespace yymw {
namespace core {

HistoryStore::HistoryStore( const HistoryConfig& cfg )
    : cfg_( cfg )
{
}

namespace {

// 从队首弹出一条并累计淘汰指标（禁止静默丢帧，DESIGN §13.8）。
void popEvicted( std::deque<HistoryEntry>& entries,
                 std::uint64_t& bytes,
                 std::atomic<std::uint64_t>& evicted,
                 std::atomic<std::uint64_t>& evicted_bytes )
{
    evicted.fetch_add( 1, std::memory_order_relaxed );
    evicted_bytes.fetch_add( entries.front().payload.size(),
                             std::memory_order_relaxed );
    bytes -= std::min( bytes,
                       static_cast<std::uint64_t>(
                           entries.front().payload.size() ) );
    entries.pop_front();
}

}  // namespace

void HistoryStore::put( const std::string& topic,
                         const std::string& src_uuid,
                         std::uint64_t seq,
                         std::uint64_t ts_ms,
                         const char* data,
                         std::size_t len )
{
    if ( data == nullptr || len == 0 )
    {
        return;
    }
    // 分块碎片不入历史（DESIGN §18.4）：超过 chunked.threshold 的拷贝消息被
    // 发布端切成多条 chunk（重组在订阅端 mw 层），单条碎片无法独立回放；
    // 视频帧等大帧天然走分块路径，在此一并排除，避免污染缓存与回放。
    if ( chunked::isChunkHeader( data, len ) )
    {
        chunked_skipped_.fetch_add( 1, std::memory_order_relaxed );
        return;
    }
    // 单帧超过整 topic 上限：拒存并计数（不挤掉全部历史）
    if ( cfg_.max_bytes_per_topic > 0
         && len > cfg_.max_bytes_per_topic )
    {
        rejected_.fetch_add( 1, std::memory_order_relaxed );
        return;
    }
    std::lock_guard<std::mutex> lk( m_ );
    auto& ring                    = rings_[ topic ];
    HistoryEntry e;
    e.src_uuid = src_uuid;
    e.seq      = seq;
    e.ts_ms    = ts_ms;
    e.payload.assign( data, len );
    ring.bytes += len;
    ring.entries.push_back( std::move( e ) );
    // 超限淘汰：TTL → depth → 字节，全部计入 evicted 指标
    if ( cfg_.ttl_ms > 0 )
    {
        while ( !ring.entries.empty() && ts_ms > ring.entries.front().ts_ms
                && ts_ms - ring.entries.front().ts_ms > cfg_.ttl_ms )
        {
            popEvicted( ring.entries, ring.bytes, evicted_, evicted_bytes_ );
        }
    }
    while ( cfg_.depth > 0 && ring.entries.size() > cfg_.depth )
    {
        popEvicted( ring.entries, ring.bytes, evicted_, evicted_bytes_ );
    }
    while ( cfg_.max_bytes_per_topic > 0 && ring.bytes > cfg_.max_bytes_per_topic
            && !ring.entries.empty() )
    {
        popEvicted( ring.entries, ring.bytes, evicted_, evicted_bytes_ );
    }
}

HistoryQueryResult HistoryStore::query( const HistoryQuery& q )
{
    HistoryQueryResult out;
    std::lock_guard<std::mutex> lk( m_ );
    auto it = rings_.find( q.topic );
    if ( it == rings_.end() )
    {
        return out;
    }
    const auto& ring = it->second;

    // 正序过滤：时间窗 + before_seq
    std::vector<const HistoryEntry*> hits;
    hits.reserve( ring.entries.size() );
    for ( const auto& e : ring.entries )
    {
        if ( q.start_ms != 0 && e.ts_ms < q.start_ms )
        {
            continue;
        }
        if ( q.stop_ms != 0 && e.ts_ms > q.stop_ms )
        {
            continue;
        }
        if ( q.before_seq != 0 && e.seq >= q.before_seq )
        {
            continue;
        }
        hits.push_back( &e );
    }
    if ( q.last_only && !hits.empty()
         && hits.size() > 1 )  // last：仅保留最新一条
    {
        hits.erase( hits.begin(), hits.end() - 1 );
    }
    const std::size_t want = q.limit != 0
                                ? std::min( static_cast<std::size_t>( q.limit ),
                                            hits.size() )
                                : hits.size();
    if ( want < hits.size() )
    {
        hits.erase( hits.begin(), hits.end() - static_cast<std::ptrdiff_t>( want ) );
    }
    // 响应总字节上限：从最旧侧丢弃并置 truncated
    if ( q.max_bytes > 0 )
    {
        std::uint64_t acc = 0;
        std::size_t keep   = 0;
        for ( auto rit = hits.rbegin(); rit != hits.rend(); ++rit )
        {
            acc += ( *rit )->payload.size();
            if ( acc > q.max_bytes )
            {
                break;
            }
            ++keep;
        }
        if ( keep < hits.size() )
        {
            hits.erase( hits.begin(),
                        hits.begin()
                            + static_cast<std::ptrdiff_t>( hits.size() - keep ) );
            out.truncated = true;
        }
    }
    out.entries.reserve( hits.size() );
    for ( const auto* e : hits )
    {
        out.entries.push_back( *e );
    }
    return out;
}

std::vector<HistoryBacklog> HistoryStore::backlog(
    const std::string& topic_filter )
{
    std::vector<HistoryBacklog> out;
    std::lock_guard<std::mutex> lk( m_ );
    for ( auto& kv : rings_ )
    {
        if ( !topic_filter.empty() && kv.first != topic_filter )
        {
            continue;
        }
        HistoryBacklog b;
        b.topic = kv.first;
        b.count = static_cast<std::uint32_t>( kv.second.entries.size() );
        b.bytes = kv.second.bytes;
        if ( !kv.second.entries.empty() )
        {
            b.min_seq = kv.second.entries.front().seq;
            b.max_seq = kv.second.entries.back().seq;
            b.min_ts_ms = kv.second.entries.front().ts_ms;
            b.max_ts_ms = kv.second.entries.back().ts_ms;
            for ( const auto& e : kv.second.entries )
            {
                b.min_seq = std::min( b.min_seq, e.seq );
                b.max_seq = std::max( b.max_seq, e.seq );
                b.min_ts_ms = std::min( b.min_ts_ms, e.ts_ms );
                b.max_ts_ms = std::max( b.max_ts_ms, e.ts_ms );
            }
        }
        out.push_back( std::move( b ) );
    }
    std::sort( out.begin(), out.end(), [ ]( const HistoryBacklog& a,
                                              const HistoryBacklog& c )
                                          { return a.topic < c.topic; } );
    return out;
}

}  // namespace core
}  // namespace yymw
