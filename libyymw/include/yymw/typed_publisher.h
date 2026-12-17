/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   类型化发布者与 Codec 定制点（INPROC_TYPED_DESIGN）
 * @file    typed_publisher.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * TypedPublisher 发布时按订阅者组合选择主数据表示：
 *   - ShmFanout   ：大数据 + 同系统 SHM 订阅者，payload 写入一片 SHM，
 *                   本进程类型订阅者共享指向同一片 SHM 的只读视图
 *                   （shared_ptr<const T>，payload 句柄持有 SHM 引用计数）；
 *   - LocalShared ：默认共享智能指针，本地 N 个线程订阅共享同一对象，
 *                   有字节/远端兴趣时编码一次经 Publisher 发送；
 *   - RemoteOnly  ：无本机类型订阅，仅编码/发送一次，不保留本地共享对象。
 ************************************************************************/

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

#include "yymw/backend.h"
#include "yymw/error_code.h"
#include "yymw/frame_pool.h"
#include "yymw/message.h"
#include "yymw/publisher.h"
#include "yymw/shm_buffer.h"
#include "yymw/typed_bus.h"

namespace yymw {

/************************************************************************
 * @brief   无编码器标记：仅适合纯本地类型化发布
 * @date    2026-12-17
 * **********************************************************************
 ************************************************************************/
template <class T>
struct NoCodec
{
    static constexpr bool kShmCapable = false;
};

/************************************************************************
 * @brief   仅适用于 trivially copyable 类型的显式直通 Codec
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 仅用于同 ABI / 同字节序的 POD（含 ShmBuffer 共享视图能力）；
 * 含指针、STL 容器、跨平台结构体不要使用，必须显式实现 Codec。
 ************************************************************************/
template <class T>
struct TrivialCodec
{
    static_assert( std::is_trivially_copyable<T>::value,
                   "TrivialCodec<T> requires trivially copyable T" );
    static constexpr bool kShmCapable = true;

    bool encode( const T& v, std::vector<std::uint8_t>& out ) const
    {
        out.resize( sizeof( T ) );
        std::memcpy( out.data(), &v, sizeof( T ) );
        return true;
    }

    bool decode( const Message& m, T& out ) const
    {
        if ( !m.data() || m.size() != sizeof( T ) )
        {
            return false;
        }
        std::memcpy( &out, m.data(), sizeof( T ) );
        return true;
    }

    std::size_t shmSize( const T& ) const { return sizeof( T ); }

    bool encodeShm( const T& v, void* dst, std::size_t size ) const
    {
        if ( dst == nullptr || size != sizeof( T ) )
        {
            return false;
        }
        std::memcpy( dst, &v, sizeof( T ) );
        return true;
    }
};

/************************************************************************
 * @brief   本次发布实际使用的主数据表示模式
 * @date    2026-12-17
 * **********************************************************************
 ************************************************************************/
enum class DeliveryMode : std::uint8_t
{
    LocalShared,
    RemoteOnly,
    ShmFanout,
};

namespace typed_detail {

template <class...>
struct void_t_impl
{
    using type = void;
};
template <class... Ts>
using void_t = typename void_t_impl<Ts...>::type;

template <class C, class T, class = void>
struct has_encode : std::false_type
{
};
template <class C, class T>
struct has_encode<C,
                  T,
                  void_t<decltype( static_cast<bool>(
                      std::declval<const C&>().encode(
                          std::declval<const T&>(),
                          std::declval<std::vector<std::uint8_t>&>() ) ) )>>
    : std::true_type
{
};

template <class C, class T, class = void>
struct has_decode : std::false_type
{
};
template <class C, class T>
struct has_decode<C,
                  T,
                  void_t<decltype( static_cast<bool>(
                      std::declval<const C&>().decode(
                          std::declval<const Message&>(),
                          std::declval<T&>() ) ) )>> : std::true_type
{
};

template <class C, class = void>
struct shm_capable : std::false_type
{
};
template <class C>
struct shm_capable<C, void_t<decltype( C::kShmCapable )>>
    : std::integral_constant<bool, C::kShmCapable != 0>
{
};

template <class C, class T, class = void>
struct has_shm_size : std::false_type
{
};
template <class C, class T>
struct has_shm_size<C,
                    T,
                    void_t<decltype( static_cast<std::size_t>(
                        std::declval<const C&>().shmSize(
                            std::declval<const T&>() ) ) )>>
    : std::true_type
{
};

template <class C, class T, class = void>
struct has_encode_shm : std::false_type
{
};
template <class C, class T>
struct has_encode_shm<C,
                      T,
                      void_t<decltype( static_cast<bool>(
                          std::declval<const C&>().encodeShm(
                              std::declval<const T&>(),
                              std::declval<void*>(),
                              std::declval<std::size_t>() ) ) )>>
    : std::true_type
{
};

}  // namespace typed_detail

/************************************************************************
 * @brief   TypedPublisher 运行上下文（由 Middleware 构造注入）
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * byte_publisher 为 nullptr 表示纯本地（createLocalPublisher）或网络未
 * 初始化；backend 裸指针在中 backend 存活期间有效（与既有 Publisher 约定
 * 一致：TypedPublisher 应先于 Middleware 销毁）。
 ************************************************************************/
struct TypedPublisherContext
{
    std::shared_ptr<LocalBus> bus;
    std::unique_ptr<Publisher> byte_publisher;
    IBackendManager* backend = nullptr;
    bool local_only          = true;
};

/************************************************************************
 * @brief   类型化发布者
 * @tparam  T 消息对象类型
 * @tparam  Codec 编码/解码/ SHM 视图定制点
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 不可拷贝、可移动；publish 后调用方不得再修改对象（共享只读约定）。
 ************************************************************************/
template <class T, class Codec = NoCodec<T>>
class TypedPublisher
{
public:
    TypedPublisher( TypedPublisherContext ctx,
                    std::string topic,
                    Codec codec = {} )
        : ctx_( std::move( ctx ) )
        , topic_( std::move( topic ) )
        , codec_( std::move( codec ) )
        , counters_( std::make_shared<Counters>() )
    {
    }

    ~TypedPublisher() = default;

    TypedPublisher( const TypedPublisher& )            = delete;
    TypedPublisher& operator=( const TypedPublisher& ) = delete;
    TypedPublisher( TypedPublisher&& ) noexcept        = default;
    TypedPublisher& operator=( TypedPublisher&& ) noexcept = default;

    /************************************************************************
     * @brief   发布 shared_ptr 对象：本进程订阅共享同一对象（零拷贝扇出）
     ************************************************************************/
    bool publish( std::shared_ptr<const T> data )
    {
        if ( !data )
        {
            return false;
        }
        return publishImpl( data.get(), data );
    }

    /************************************************************************
     * @brief   按值发布：无本地类型订阅时直接编码，不必物化 shared_ptr
     ************************************************************************/
    bool publish( const T& data ) { return publishImpl( &data, nullptr ); }

    /************************************************************************
     * @brief   就地构造并发布
     ************************************************************************/
    template <class... Args>
    bool emplace( Args&&... args )
    {
        auto p = acquire( std::forward<Args>( args )... );
        return publish( std::shared_ptr<const T>( std::move( p ) ) );
    }

    /************************************************************************
     * @brief   从帧池获取可写对象（发布前可写，发布即移交）
     ************************************************************************/
    template <class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args )
    {
        if ( !ctx_.bus )
        {
            return std::make_shared<T>( std::forward<Args>( args )... );
        }
        return ctx_.bus->acquire<T>( std::forward<Args>( args )... );
    }

    /************************************************************************
     * @brief   关闭字节侧发布器（不关闭共享 LocalBus）
     ************************************************************************/
    void shutdown()
    {
        if ( ctx_.byte_publisher )
        {
            ctx_.byte_publisher->shutdown();
        }
    }

    [[nodiscard]] bool isInitialized() const { return ctx_.bus != nullptr; }

    [[nodiscard]] std::uint64_t publishedCount() const
    {
        return counters_->published.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t localSubscriberCount() const
    {
        return ctx_.bus ? ctx_.bus->subscriberCount( topic_ ) : 0;
    }

    [[nodiscard]] std::uint64_t encodedCount() const
    {
        return counters_->encoded.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t encodeFailures() const
    {
        return counters_->encode_failures.load( std::memory_order_relaxed );
    }

    [[nodiscard]] DeliveryMode lastMode() const
    {
        return static_cast<DeliveryMode>(
            counters_->last_mode.load( std::memory_order_relaxed ) );
    }

    [[nodiscard]] ErrorCode lastError() const
    {
        return static_cast<ErrorCode>(
            counters_->last_error.load( std::memory_order_relaxed ) );
    }

private:
    struct Counters
    {
        std::atomic<std::uint64_t> published { 0 };
        std::atomic<std::uint64_t> encoded { 0 };
        std::atomic<std::uint64_t> encode_failures { 0 };
        std::atomic<std::uint8_t> last_mode {
            static_cast<std::uint8_t>( DeliveryMode::LocalShared )
        };
        std::atomic<std::uint32_t> last_error {
            static_cast<std::uint32_t>( ErrorCode::Ok )
        };
    };

    void setMode( DeliveryMode m )
    {
        counters_->last_mode.store( static_cast<std::uint8_t>( m ),
                                    std::memory_order_relaxed );
    }

    void setError( ErrorCode e )
    {
        counters_->last_error.store( static_cast<std::uint32_t>( e ),
                                     std::memory_order_relaxed );
    }

    bool deliverLocal( const std::shared_ptr<const T>& data )
    {
        if ( !ctx_.bus || !data )
        {
            return false;
        }
        ctx_.bus->publish<T>( topic_, data );
        return true;
    }

    ByteInterest queryInterest() const
    {
        if ( ctx_.local_only || ctx_.backend == nullptr
             || ctx_.byte_publisher == nullptr )
        {
            return ByteInterest {};
        }
        return ctx_.backend->byteInterest( topic_ );
    }

    bool encodeBytesFallback( const T& src,
                              std::vector<std::uint8_t>& out ) const
    {
        if constexpr ( typed_detail::has_encode<Codec, T>::value )
        {
            return static_cast<bool>( codec_.encode( src, out ) );
        }
        else
        {
            (void)src;
            (void)out;
            return false;
        }
    }

    /************************************************************************
     * @remarks
     * 仅当 Codec 提供 decode 时才能从 SHM 还原本地类型视图。
     ************************************************************************/
    bool decodeFromMessage( const Message& m, T& out ) const
    {
        if constexpr ( typed_detail::has_decode<Codec, T>::value )
        {
            return static_cast<bool>( codec_.decode( m, out ) );
        }
        else
        {
            (void)m;
            (void)out;
            return false;
        }
    }

    bool publishImpl( const T* src, std::shared_ptr<const T> shared )
    {
        if ( src == nullptr || !ctx_.bus || ctx_.bus->isClosed() )
        {
            return false;
        }
        counters_->published.fetch_add( 1, std::memory_order_relaxed );

        const std::size_t local_count = ctx_.bus->subscriberCount( topic_ );
        const bool has_local          = local_count != 0;
        const ByteInterest interest   = queryInterest();
        const bool has_byte           = interest.hasAny();

        // 有本机类型订阅且尚未持有 shared_ptr 时物化一份共享对象
        if ( has_local && !shared )
        {
            if constexpr ( std::is_copy_constructible<T>::value )
            {
                shared =
                    std::shared_ptr<const T>( std::make_shared<T>( *src ) );
            }
            else
            {
                return false;
            }
        }

        // ---- ShmFanout：大数据 + 同系统 SHM 订阅者 ----
        constexpr bool can_shm =
            typed_detail::shm_capable<Codec>::value
            && typed_detail::has_shm_size<Codec, T>::value
            && typed_detail::has_encode_shm<Codec, T>::value
            && std::is_default_constructible<T>::value;
        if ( has_byte && can_shm && interest.same_host_shm_peers > 0
             && ctx_.byte_publisher && ctx_.backend )
        {
            if constexpr ( can_shm )
            {
                const std::size_t size =
                    static_cast<std::size_t>( codec_.shmSize( *src ) );
                if ( size > 0 )
                {
                    ShmBuffer buf = ctx_.byte_publisher->borrow( size );
                    if ( buf.valid() && buf.isShm() && buf.size() >= size )
                    {
                        bool wrote = false;
                        if constexpr ( typed_detail::has_encode_shm<Codec,
                                                                    T>::value )
                        {
                            wrote = static_cast<bool>( codec_.encodeShm(
                                *src, buf.data(), buf.size() ) );
                        }
                        if ( wrote )
                        {
                            counters_->encoded.fetch_add(
                                1, std::memory_order_relaxed );
                            bool local_ok = false;
                            if ( has_local )
                            {
                                // 本进程类型订阅共享同一片 SHM 的只读视图：
                                // decode 一次得到 payload 句柄指向 SHM 的 T，
                                // 引用计数由 Message/ShmBuffer 持有的
                                // SegmentPtr 维系；所有本地订阅共享该对象。
                                bool view_ok = false;
                                Message view = ctx_.backend->shareShm( buf );
                                if ( view.valid() )
                                {
                                    auto obj = std::make_shared<T>();
                                    if ( decodeFromMessage( view, *obj ) )
                                    {
                                        std::shared_ptr<const T> view_ptr =
                                            std::move( obj );
                                        local_ok = deliverLocal( view_ptr );
                                        view_ok  = local_ok;
                                    }
                                    else if ( ctx_.bus )
                                    {
                                        ctx_.bus->noteDecodeFailure();
                                    }
                                }
                                if ( !view_ok )
                                {
                                    // 降级：本地类型订阅仍拿共享对象
                                    local_ok = deliverLocal( shared );
                                }
                            }
                            const bool byte_ok =
                                ctx_.byte_publisher->publish( std::move( buf ) );
                            setMode( DeliveryMode::ShmFanout );
                            setError( byte_ok ? ErrorCode::Ok
                                              : ctx_.byte_publisher->lastError() );
                            return local_ok || byte_ok;
                        }
                    }
                }
            }
        }

        // ---- LocalShared / RemoteOnly ----
        bool local_ok = true;
        if ( has_local )
        {
            local_ok = deliverLocal( shared );
        }

        bool byte_ok = true;
        if ( has_byte )
        {
            std::vector<std::uint8_t> bytes;
            if ( encodeBytesFallback( *src, bytes ) )
            {
                counters_->encoded.fetch_add( 1, std::memory_order_relaxed );
                byte_ok = ctx_.byte_publisher
                              ? ctx_.byte_publisher->publish( bytes.data(),
                                                              bytes.size() )
                              : false;
                if ( !byte_ok )
                {
                    setError( ctx_.byte_publisher
                                  ? ctx_.byte_publisher->lastError()
                                  : ErrorCode::NotInitialized );
                }
                else
                {
                    setError( ErrorCode::Ok );
                }
            }
            else
            {
                counters_->encode_failures.fetch_add(
                    1, std::memory_order_relaxed );
                setError( ErrorCode::Unsupported );
                byte_ok = false;
            }
        }
        else
        {
            setError( ErrorCode::Ok );
        }

        if ( has_local )
        {
            setMode( DeliveryMode::LocalShared );
            return local_ok;
        }
        setMode( DeliveryMode::RemoteOnly );
        return has_byte ? byte_ok : true;
    }

    TypedPublisherContext ctx_;
    std::string topic_;
    Codec codec_;
    std::shared_ptr<Counters> counters_;
};

}  // namespace yymw
