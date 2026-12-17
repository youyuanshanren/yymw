/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   进程内类型化消息总线（INPROC_TYPED_DESIGN）
 * @file    typed_bus.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 同进程类型化 pub/sub：消息本体为 std::shared_ptr<const T>，按 topic +
 * 通配符（* / ** / #）路由，每订阅独立 strand（串行 FIFO）+ 有界队列，
 * 回调在工作线程异步执行，所有 API 线程安全、可重入。
 * 与传输后端解耦，可独立构造使用，也可由 Middleware 持有。
 ************************************************************************/

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <typeindex>
#include <typeinfo>
#include <utility>

#include "yymw/config.h"
#include "yymw/export.h"
#include "yymw/frame_pool.h"

namespace yymw {

/************************************************************************
 * @brief   类型化订阅的消息来源掩码
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * Local  = 本进程 LocalBus 路由；
 * Remote = 后端远端（含同机其他进程/跨设备）字节或 SHM 消息，经 Codec
 *          decode 后汇入同一订阅 strand；
 * All    = 两者同时接收，本地与远端源在该回调上串行 FIFO。
 ************************************************************************/
enum class SourceMask : std::uint8_t
{
    Local  = 1,
    Remote = 2,
    All    = 3,
};

inline constexpr SourceMask operator|( SourceMask a, SourceMask b ) noexcept
{
    return static_cast<SourceMask>( static_cast<std::uint8_t>( a )
                                    | static_cast<std::uint8_t>( b ) );
}

inline constexpr SourceMask operator&( SourceMask a, SourceMask b ) noexcept
{
    return static_cast<SourceMask>( static_cast<std::uint8_t>( a )
                                    & static_cast<std::uint8_t>( b ) );
}

inline constexpr bool hasSource( SourceMask mask, SourceMask bit ) noexcept
{
    return ( static_cast<std::uint8_t>( mask )
             & static_cast<std::uint8_t>( bit ) )
           != 0;
}

/************************************************************************
 * @brief   本地类型总线统计快照
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API LocalBusStats
{
    std::uint64_t published       = 0;  ///< 发布次数
    std::uint64_t delivered       = 0;  ///< 匹配投递尝试次数
    std::uint64_t no_subscriber   = 0;  ///< 无匹配订阅者丢弃次数
    std::uint64_t type_mismatch   = 0;  ///< 类型不匹配次数
    std::uint64_t callback_errors = 0;  ///< 回调抛异常次数
    std::uint64_t dropped         = 0;  ///< 队列满丢弃次数
    std::uint64_t pool_acquire    = 0;  ///< 池化取帧次数
    std::uint64_t pool_fallback   = 0;  ///< 池满回退次数
    std::uint64_t decode_failures = 0;  ///< 远端 decode 失败次数
};

namespace bus_detail {

struct State;

/************************************************************************
 * @brief   类型擦除后的消息载体
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * data 保留原始 shared_ptr<T> 的控制块与自定义 deleter（池化对象还池）。
 ************************************************************************/
struct Sample
{
    std::type_index type { typeid( void ) };
    std::shared_ptr<const void> data;
    std::uint64_t seq = 0;
    std::chrono::steady_clock::time_point stamp {};
    std::string topic;
};

/************************************************************************
 * @brief   订阅公共基类（active 标志 + per-sub strand）
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * strand 保证同一订阅的回调串行 FIFO：任意时刻至多一个 drain 任务在
 * 线程池中执行。
 ************************************************************************/
struct SubBase : std::enable_shared_from_this<SubBase>
{
    virtual ~SubBase() = default;

    virtual void deliver( const Sample& s ) = 0;
    virtual void drain( State& st )        = 0;

    std::atomic<bool> active { true };
    std::atomic<std::uint64_t> mismatch { 0 };

    std::mutex strand_mutex;
    std::deque<Sample> pending;
    bool scheduled = false;  // guarded by strand_mutex
};

// ---- 非模板辅助（定义见 typed_bus.cpp，供模板实例化跨库调用）----
YYMW_API void onMismatch( SubBase& sub, const std::weak_ptr<State>& wst );
YYMW_API void strandDeliver( SubBase& sub,
                             const std::weak_ptr<State>& wst,
                             const Sample& s );
YYMW_API bool strandNext( SubBase& sub, Sample& s );
YYMW_API void onCallbackError( State& st );

/************************************************************************
 * @brief   类型化订阅实现（薄模板：类型检查 + 回调执行）
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 其余队列/调度/统计逻辑在 typed_bus.cpp 中实现。
 ************************************************************************/
template <class T>
struct SubImpl : SubBase
{
    std::function<void( std::shared_ptr<const T> )> cb;
    std::function<void( std::shared_ptr<const T>, const std::string& )> cb_topic;
    std::weak_ptr<State> state;

    void deliver( const Sample& s ) override
    {
        if ( s.type != std::type_index( typeid( T ) ) )
        {
            onMismatch( *this, state );
            return;
        }
        strandDeliver( *this, state, s );
    }

    void drain( State& st ) override
    {
        for ( ;; )
        {
            Sample s;
            if ( !strandNext( *this, s ) )
            {
                return;
            }
            auto p = std::static_pointer_cast<const T>( s.data );
            try
            {
                if ( cb_topic )
                {
                    cb_topic( p, s.topic );
                }
                else if ( cb )
                {
                    cb( p );
                }
            }
            catch ( ... )
            {
                onCallbackError( st );
            }
        }
    }
};

// ---- 其余非模板辅助 ----
YYMW_API void publishSample( State& st, const std::string& topic, Sample s );
YYMW_API std::uint64_t registerSub( State& st,
                                    const std::string& pattern,
                                    std::shared_ptr<SubBase> impl );
YYMW_API void removeEntry( State& st, std::uint64_t id );
YYMW_API bool isValidTopic( const std::string& topic );
YYMW_API bool isValidSubPattern( const std::string& pattern );

YYMW_API bool framePoolEnabled( const State& st );
YYMW_API PoolCore* getOrCreatePool( State& st,
                                    std::type_index ti,
                                    std::shared_ptr<PoolCore> ( *factory )(
                                        const InprocConfig&,
                                        std::atomic<std::uint64_t>* ) );
YYMW_API PoolCore* peekPool( const State& st, std::type_index ti );
YYMW_API void notePoolAcquire( State& st );

YYMW_API void noteDecodeFailure( const std::weak_ptr<State>& wst );
YYMW_API void feedExternal( const std::weak_ptr<State>& wst,
                            const std::shared_ptr<SubBase>& sub,
                            const std::string& topic,
                            std::type_index type,
                            std::shared_ptr<const void> data );

template <class T>
std::shared_ptr<PoolCore> makePool( const InprocConfig& cfg,
                                    std::atomic<std::uint64_t>* sink )
{
    std::size_t cap = cfg.pool_capacity;
    if ( cap == 0 )
    {
        cap = cfg.queue_capacity / 4;
        if ( cap == 0 )
        {
            cap = 1;
        }
    }
    return std::make_shared<FramePool<T>>( cap, sink );
}

}  // namespace bus_detail

template <class T>
class TypedSubscription;

/************************************************************************
 * @brief   进程内类型化消息总线（多实例，非全局单例）
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 由 Middleware 或调用方持有；句柄持有 weak_ptr<State>，可安全晚于
 * LocalBus 析构。不可在工作线程回调内调用 close() 或销毁 LocalBus。
 ************************************************************************/
class YYMW_API LocalBus
{
public:
    struct PoolStats
    {
        std::size_t capacity   = 0;
        std::size_t slots      = 0;
        std::size_t inUse      = 0;
        std::uint64_t recycled = 0;
        std::uint64_t fallback = 0;
    };

    explicit LocalBus( InprocConfig opts = {} );
    ~LocalBus();

    LocalBus( const LocalBus& )            = delete;
    LocalBus& operator=( const LocalBus& ) = delete;
    LocalBus( LocalBus&& )                 = delete;
    LocalBus& operator=( LocalBus&& )      = delete;

    template <class T>
    TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T> )> handler );

    template <class T>
    TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T>, const std::string& )>
            handler );

    /************************************************************************
     * @brief   创建不参与本地路由的订阅 sink（供远端类型订阅投递）
     * **********************************************************************
     * @remarks
     * 内部接口：Middleware 实现 SourceMask::Remote 时用其承载同一个回调
     * strand，远端解码后的对象通过 feedExternal 汇入。
     ************************************************************************/
    template <class T>
    TypedSubscription<T> createSink(
        std::function<void( std::shared_ptr<const T> )> handler );

    template <class T>
    void publish( const std::string& topic,
                  std::shared_ptr<const T> data );

    template <class T, class... Args>
    void emplace( const std::string& topic, Args&&... args );

    template <class T, class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args );

    template <class T>
    [[nodiscard]] PoolStats poolStats() const;

    [[nodiscard]] LocalBusStats stats() const;
    [[nodiscard]] std::size_t subscriberCount(
        const std::string& topic_or_pattern ) const;
    [[nodiscard]] bool isClosed() const;
    /// 记录一次远端类型解码失败（供 Middleware 远端类型订阅统计）
    void noteDecodeFailure();
    void close();

private:
    friend class Middleware;

    std::shared_ptr<bus_detail::State> state_;
};

/************************************************************************
 * @brief   类型化订阅 RAII 句柄：析构/reset 自动退订，可安全晚于
 *          LocalBus 析构
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 可移动不可拷贝；退订不等待在途回调，尚未执行的已入队消息会被跳过。
 ************************************************************************/
template <class T>
class TypedSubscription
{
public:
    TypedSubscription() = default;

    TypedSubscription( TypedSubscription&& other ) noexcept
        : state_( std::move( other.state_ ) )
        , impl_( std::move( other.impl_ ) )
        , id_( other.id_ )
        , auxiliary_( std::move( other.auxiliary_ ) )
    {
        other.id_ = 0;
    }

    TypedSubscription& operator=( TypedSubscription&& other ) noexcept
    {
        if ( this != &other )
        {
            reset();
            state_     = std::move( other.state_ );
            impl_      = std::move( other.impl_ );
            id_        = other.id_;
            auxiliary_ = std::move( other.auxiliary_ );
            other.id_  = 0;
        }
        return *this;
    }

    TypedSubscription( const TypedSubscription& )            = delete;
    TypedSubscription& operator=( const TypedSubscription& ) = delete;

    ~TypedSubscription() { reset(); }

    void reset()
    {
        if ( impl_ )
        {
            impl_->active.store( false, std::memory_order_release );
            if ( id_ != 0 )
            {
                if ( auto st = state_.lock() )
                {
                    bus_detail::removeEntry( *st, id_ );
                }
            }
        }
        impl_.reset();
        auxiliary_.reset();
        id_ = 0;
    }

    [[nodiscard]] std::uint64_t mismatchCount() const
    {
        return impl_ ? impl_->mismatch.load( std::memory_order_relaxed ) : 0;
    }

    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class LocalBus;
    friend class Middleware;

    TypedSubscription( std::weak_ptr<bus_detail::State> st,
                       std::shared_ptr<bus_detail::SubBase> impl,
                       std::uint64_t id )
        : state_( std::move( st ) )
        , impl_( std::move( impl ) )
        , id_( id )
    {
    }

    std::weak_ptr<bus_detail::State> state_;
    std::shared_ptr<bus_detail::SubBase> impl_;
    std::uint64_t id_ = 0;
    std::shared_ptr<void> auxiliary_;
};

template <class T>
TypedSubscription<T> LocalBus::subscribe(
    const std::string& pattern,
    std::function<void( std::shared_ptr<const T> )> handler )
{
    if ( !state_ )
    {
        return {};
    }
    auto impl    = std::make_shared<bus_detail::SubImpl<T>>();
    impl->cb     = std::move( handler );
    impl->state  = state_;
    auto id = bus_detail::registerSub(
        *state_, pattern, std::static_pointer_cast<bus_detail::SubBase>( impl ) );
    if ( id == 0 )
    {
        return {};
    }
    return TypedSubscription<T>( state_, std::move( impl ), id );
}

template <class T>
TypedSubscription<T> LocalBus::subscribe(
    const std::string& pattern,
    std::function<void( std::shared_ptr<const T>, const std::string& )>
        handler )
{
    if ( !state_ )
    {
        return {};
    }
    auto impl      = std::make_shared<bus_detail::SubImpl<T>>();
    impl->cb_topic = std::move( handler );
    impl->state    = state_;
    auto id = bus_detail::registerSub(
        *state_, pattern, std::static_pointer_cast<bus_detail::SubBase>( impl ) );
    if ( id == 0 )
    {
        return {};
    }
    return TypedSubscription<T>( state_, std::move( impl ), id );
}

template <class T>
TypedSubscription<T> LocalBus::createSink(
    std::function<void( std::shared_ptr<const T> )> handler )
{
    if ( !state_ )
    {
        return {};
    }
    auto impl   = std::make_shared<bus_detail::SubImpl<T>>();
    impl->cb    = std::move( handler );
    impl->state = state_;
    return TypedSubscription<T>(
        state_, std::static_pointer_cast<bus_detail::SubBase>( impl ), 0 );
}

template <class T>
void LocalBus::publish( const std::string& topic,
                        std::shared_ptr<const T> data )
{
    if ( !state_ || !data )
    {
        return;
    }
    bus_detail::Sample s;
    s.type = std::type_index( typeid( T ) );
    s.data = std::shared_ptr<const void>( std::move( data ) );
    s.topic = topic;
    bus_detail::publishSample( *state_, topic, std::move( s ) );
}

template <class T, class... Args>
void LocalBus::emplace( const std::string& topic, Args&&... args )
{
    auto p = acquire<T>( std::forward<Args>( args )... );
    publish<T>( topic, std::move( p ) );
}

template <class T, class... Args>
std::shared_ptr<T> LocalBus::acquire( Args&&... args )
{
    if ( !state_ || !bus_detail::framePoolEnabled( *state_ ) )
    {
        return std::make_shared<T>( std::forward<Args>( args )... );
    }
    PoolCore* core = bus_detail::getOrCreatePool(
        *state_, std::type_index( typeid( T ) ), &bus_detail::makePool<T> );
    if ( core == nullptr )
    {
        return std::make_shared<T>( std::forward<Args>( args )... );
    }
    bus_detail::notePoolAcquire( *state_ );
    auto* pool = static_cast<FramePool<T>*>( core );
    return pool->acquire( std::forward<Args>( args )... );
}

template <class T>
LocalBus::PoolStats LocalBus::poolStats() const
{
    PoolStats out;
    if ( !state_ )
    {
        return out;
    }
    PoolCore* core = bus_detail::peekPool( *state_, std::type_index( typeid( T ) ) );
    if ( core == nullptr )
    {
        return out;
    }
    out.capacity = core->capacity();
    out.slots    = core->slots();
    out.inUse    = core->inUse();
    out.recycled = core->recycled();
    out.fallback = core->fallback();
    return out;
}

}  // namespace yymw
