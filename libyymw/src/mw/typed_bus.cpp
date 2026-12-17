/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   进程内类型化消息总线实现
 * @file    typed_bus.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/typed_bus.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "topic_matcher.h"

namespace yymw {
namespace bus_detail {

struct State
{
    explicit State( InprocConfig o )
        : opts( std::move( o ) )
        , drop_oldest( opts.overflow != "drop_newest" )
    {
        if ( opts.queue_capacity == 0 )
        {
            opts.queue_capacity = 1;
        }
        startWorkers();
    }

    ~State() { close(); }

    State( const State& )            = delete;
    State& operator=( const State& ) = delete;

    void startWorkers()
    {
        std::size_t n = opts.workers == 0 ? 1 : opts.workers;
        workers.reserve( n );
        for ( std::size_t i = 0; i < n; ++i )
        {
            workers.emplace_back(
                [ this ]
                {
                    {
                        std::lock_guard<std::mutex> lk( worker_ids_m );
                        worker_ids.push_back( std::this_thread::get_id() );
                    }
                    workerLoop();
                } );
        }
    }

    void workerLoop()
    {
        for ( ;; )
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk( q_mutex );
                q_cv.wait( lk,
                           [ this ]
                           { return stop_worker || !tasks.empty(); } );
                if ( tasks.empty() )
                {
                    if ( stop_worker )
                    {
                        break;
                    }
                    continue;
                }
                task = std::move( tasks.front() );
                tasks.pop_front();
            }
            if ( task )
            {
                task();
            }
        }
    }

    bool enqueue( std::function<void()> fn )
    {
        {
            std::lock_guard<std::mutex> lk( q_mutex );
            if ( stop_worker )
            {
                return false;
            }
            tasks.push_back( std::move( fn ) );
        }
        q_cv.notify_one();
        return true;
    }

    void close()
    {
        bool expected = false;
        if ( !closed.compare_exchange_strong( expected, true,
                                               std::memory_order_acq_rel ) )
        {
            // 幂等：首个调用者负责 join；后续调用若仍有可 join 线程也尝试
            joinWorkers();
            return;
        }
        {
            std::lock_guard<std::mutex> lk( q_mutex );
            stop_worker = true;
        }
        q_cv.notify_all();
        joinWorkers();
    }

    void joinWorkers()
    {
        const auto self = std::this_thread::get_id();
        for ( auto& t : workers )
        {
            if ( t.joinable() && t.get_id() != self )
            {
                t.join();
            }
        }
        finished.store( true, std::memory_order_release );
    }

    struct Entry
    {
        std::uint64_t id = 0;
        std::string pattern;
        core::TopicMatcher matcher;
        std::weak_ptr<SubBase> sub;
    };

    InprocConfig opts;
    bool drop_oldest = true;

    std::atomic<bool> closed { false };
    std::atomic<bool> finished { false };

    std::mutex q_mutex;
    std::condition_variable q_cv;
    std::deque<std::function<void()>> tasks;
    bool stop_worker = false;
    std::vector<std::thread> workers;

    std::mutex worker_ids_m;
    std::vector<std::thread::id> worker_ids;

    std::mutex route_m;
    std::vector<Entry> entries;
    std::uint64_t next_id = 1;

    std::atomic<std::uint64_t> seq { 0 };
    std::atomic<std::uint64_t> published { 0 };
    std::atomic<std::uint64_t> delivered { 0 };
    std::atomic<std::uint64_t> no_subscriber { 0 };
    std::atomic<std::uint64_t> type_mismatch { 0 };
    std::atomic<std::uint64_t> callback_errors { 0 };
    std::atomic<std::uint64_t> dropped { 0 };
    std::atomic<std::uint64_t> pool_acquire { 0 };
    std::atomic<std::uint64_t> pool_fallback { 0 };
    std::atomic<std::uint64_t> decode_failures { 0 };

    mutable std::mutex pool_m;
    std::unordered_map<std::type_index, std::shared_ptr<PoolCore>> pools;
};

bool isValidTopic( const std::string& topic )
{
    return core::isValidExactTopic( topic );
}

bool isValidSubPattern( const std::string& pattern )
{
    return core::isValidPattern( pattern );
}

void onMismatch( SubBase& sub, const std::weak_ptr<State>& wst )
{
    sub.mismatch.fetch_add( 1, std::memory_order_relaxed );
    if ( auto st = wst.lock() )
    {
        st->type_mismatch.fetch_add( 1, std::memory_order_relaxed );
    }
}

void strandDeliver( SubBase& sub,
                    const std::weak_ptr<State>& wst,
                    const Sample& s )
{
    auto st = wst.lock();
    if ( !st )
    {
        return;
    }
    bool schedule = false;
    {
        std::lock_guard<std::mutex> lk( sub.strand_mutex );
        if ( !sub.active.load( std::memory_order_acquire ) )
        {
            return;
        }
        if ( sub.pending.size() >= st->opts.queue_capacity )
        {
            st->dropped.fetch_add( 1, std::memory_order_relaxed );
            if ( st->drop_oldest )
            {
                sub.pending.pop_front();
            }
            else
            {
                return;  // DropNewest：丢弃新消息
            }
        }
        sub.pending.push_back( s );
        if ( !sub.scheduled )
        {
            sub.scheduled = true;
            schedule      = true;
        }
    }
    if ( !schedule )
    {
        return;
    }
    std::shared_ptr<SubBase> self;
    try
    {
        self = sub.shared_from_this();
    }
    catch ( ... )
    {
        return;
    }
    const bool queued = st->enqueue(
        [ self, wst ]
        {
            if ( auto locked = wst.lock() )
            {
                self->drain( *locked );
            }
        } );
    if ( !queued )
    {
        std::lock_guard<std::mutex> lk( sub.strand_mutex );
        sub.scheduled = false;
    }
}

bool strandNext( SubBase& sub, Sample& s )
{
    std::lock_guard<std::mutex> lk( sub.strand_mutex );
    if ( !sub.active.load( std::memory_order_acquire ) )
    {
        sub.pending.clear();
        sub.scheduled = false;
        return false;
    }
    if ( sub.pending.empty() )
    {
        sub.scheduled = false;
        return false;
    }
    s = std::move( sub.pending.front() );
    sub.pending.pop_front();
    return true;
}

void onCallbackError( State& st )
{
    st.callback_errors.fetch_add( 1, std::memory_order_relaxed );
}

void publishSample( State& st, const std::string& topic, Sample s )
{
    if ( st.closed.load( std::memory_order_acquire ) )
    {
        return;
    }
    if ( !isValidTopic( topic ) )
    {
        return;
    }
    st.published.fetch_add( 1, std::memory_order_relaxed );
    s.seq   = st.seq.fetch_add( 1, std::memory_order_relaxed ) + 1;
    s.stamp = std::chrono::steady_clock::now();
    s.topic = topic;

    std::vector<std::shared_ptr<SubBase>> targets;
    {
        std::lock_guard<std::mutex> lk( st.route_m );
        auto& entries = st.entries;
        for ( auto it = entries.begin(); it != entries.end(); )
        {
            if ( it->sub.expired() )
            {
                it = entries.erase( it );
                continue;
            }
            if ( it->matcher.match( topic ) )
            {
                if ( auto sub = it->sub.lock() )
                {
                    targets.push_back( std::move( sub ) );
                }
            }
            ++it;
        }
    }
    if ( targets.empty() )
    {
        st.no_subscriber.fetch_add( 1, std::memory_order_relaxed );
        return;
    }
    for ( auto& sub : targets )
    {
        st.delivered.fetch_add( 1, std::memory_order_relaxed );
        sub->deliver( s );
    }
}

std::uint64_t registerSub( State& st,
                           const std::string& pattern,
                           std::shared_ptr<SubBase> impl )
{
    if ( !impl || !isValidSubPattern( pattern ) )
    {
        return 0;
    }
    if ( st.closed.load( std::memory_order_acquire ) )
    {
        return 0;
    }
    std::lock_guard<std::mutex> lk( st.route_m );
    const std::uint64_t id = st.next_id++;
    State::Entry e;
    e.id      = id;
    e.pattern = pattern;
    e.matcher.compile( pattern );
    e.sub = impl;
    st.entries.push_back( std::move( e ) );
    return id;
}

void removeEntry( State& st, std::uint64_t id )
{
    std::lock_guard<std::mutex> lk( st.route_m );
    auto& entries = st.entries;
    entries.erase( std::remove_if( entries.begin(),
                                   entries.end(),
                                   [ id ]( const State::Entry& e )
                                   { return e.id == id; } ),
                   entries.end() );
}

bool framePoolEnabled( const State& st )
{
    return st.opts.enable_frame_pool;
}

PoolCore* getOrCreatePool( State& st,
                           std::type_index ti,
                           std::shared_ptr<PoolCore> ( *factory )(
                               const InprocConfig&,
                               std::atomic<std::uint64_t>* ) )
{
    std::lock_guard<std::mutex> lk( st.pool_m );
    auto it = st.pools.find( ti );
    if ( it != st.pools.end() )
    {
        return it->second.get();
    }
    auto pool = factory( st.opts, &st.pool_fallback );
    if ( !pool )
    {
        return nullptr;
    }
    PoolCore* raw = pool.get();
    st.pools.emplace( ti, std::move( pool ) );
    return raw;
}

PoolCore* peekPool( const State& st, std::type_index ti )
{
    std::lock_guard<std::mutex> lk( st.pool_m );
    auto it = st.pools.find( ti );
    return it == st.pools.end() ? nullptr : it->second.get();
}

void notePoolAcquire( State& st )
{
    st.pool_acquire.fetch_add( 1, std::memory_order_relaxed );
}

void noteDecodeFailure( const std::weak_ptr<State>& wst )
{
    if ( auto st = wst.lock() )
    {
        st->decode_failures.fetch_add( 1, std::memory_order_relaxed );
    }
}

void feedExternal( const std::weak_ptr<State>& wst,
                   const std::shared_ptr<SubBase>& sub,
                   const std::string& topic,
                   std::type_index type,
                   std::shared_ptr<const void> data )
{
    if ( !sub || !data )
    {
        return;
    }
    Sample s;
    s.type  = type;
    s.data  = std::move( data );
    s.topic = topic;
    if ( auto st = wst.lock() )
    {
        s.seq   = st->seq.fetch_add( 1, std::memory_order_relaxed ) + 1;
        s.stamp = std::chrono::steady_clock::now();
        st->delivered.fetch_add( 1, std::memory_order_relaxed );
    }
    sub->deliver( s );
}

}  // namespace bus_detail

LocalBus::LocalBus( InprocConfig opts )
    : state_( std::make_shared<bus_detail::State>( std::move( opts ) ) )
{
}

LocalBus::~LocalBus()
{
    if ( state_ )
    {
        state_->close();
    }
}

LocalBusStats LocalBus::stats() const
{
    LocalBusStats out;
    if ( !state_ )
    {
        return out;
    }
    out.published       = state_->published.load( std::memory_order_relaxed );
    out.delivered       = state_->delivered.load( std::memory_order_relaxed );
    out.no_subscriber   = state_->no_subscriber.load( std::memory_order_relaxed );
    out.type_mismatch   = state_->type_mismatch.load( std::memory_order_relaxed );
    out.callback_errors = state_->callback_errors.load( std::memory_order_relaxed );
    out.dropped         = state_->dropped.load( std::memory_order_relaxed );
    out.pool_acquire    = state_->pool_acquire.load( std::memory_order_relaxed );
    out.pool_fallback =
        state_->pool_fallback.load( std::memory_order_relaxed );
    out.decode_failures =
        state_->decode_failures.load( std::memory_order_relaxed );
    return out;
}

std::size_t LocalBus::subscriberCount( const std::string& topic_or_pattern ) const
{
    if ( !state_ )
    {
        return 0;
    }
    const bool as_pattern = topic_or_pattern.find( '*' ) != std::string::npos
                            || topic_or_pattern.find( '#' ) != std::string::npos;
    core::TopicMatcher matcher;
    if ( !as_pattern )
    {
        matcher.compile( topic_or_pattern );
    }
    std::lock_guard<std::mutex> lk( state_->route_m );
    std::size_t count = 0;
    for ( const auto& e : state_->entries )
    {
        if ( e.sub.expired() )
        {
            continue;
        }
        if ( as_pattern )
        {
            if ( e.pattern == topic_or_pattern )
            {
                ++count;
            }
        }
        else if ( matcher.match( topic_or_pattern ) )
        {
            ++count;
        }
    }
    return count;
}

bool LocalBus::isClosed() const
{
    return !state_ || state_->closed.load( std::memory_order_acquire );
}

void LocalBus::noteDecodeFailure()
{
    if ( state_ )
    {
        state_->decode_failures.fetch_add( 1, std::memory_order_relaxed );
    }
}

void LocalBus::close()
{
    if ( state_ )
    {
        state_->close();
    }
}

}  // namespace yymw
