#include "zmq_backend.h"

#if defined( YYMW_HAS_ZMQ )

#include <zmq.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yymw/message.h"

namespace yymw {
namespace {

/************************************************************************
 * @brief 把 zenoh 风格端点转换为 ZMQ 端点
 *
 *   "tcp/127.0.0.1:7447" -> "tcp://127.0.0.1:7447"
 *   "tcp://..."          -> 原样返回
 ************************************************************************/
std::string to_zmq_endpoint( const std::string& endpoint,
                             const char*        fallback )
{
    if ( endpoint.empty() )
    {
        return fallback;
    }
    if ( endpoint.find( "://" ) != std::string::npos )
    {
        return endpoint;
    }
    const auto slash = endpoint.find( '/' );
    if ( slash == std::string::npos )
    {
        return fallback;
    }
    return endpoint.substr( 0, slash ) + "://" + endpoint.substr( slash + 1 );
}

std::string recv_string( void* sock )
{
    zmq_msg_t msg;
    zmq_msg_init( &msg );
    const int n = zmq_msg_recv( &msg, sock, 0 );
    std::string out;
    if ( n >= 0 )
    {
        out.assign( static_cast<const char*>( zmq_msg_data( &msg ) ),
                    static_cast<std::size_t>( n ) );
    }
    zmq_msg_close( &msg );
    return out;
}

}  // namespace

/************************************************************************
 * @brief ZMQ 后端管理
 ************************************************************************/
class ZmqBackend final : public IBackendManager
{
public:
    explicit ZmqBackend( const Config& config )
        : config_( config )
    {
    }

    ~ZmqBackend() override { shutdown(); }

    bool initialize() override
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        if ( initialized_ )
        {
            return true;
        }
        context_ = zmq_ctx_new();
        if ( context_ == nullptr )
        {
            return false;
        }
        zmq_ctx_set( context_, ZMQ_IO_THREADS, 1 );
        initialized_ = true;
        return true;
    }

    void shutdown() override
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        if ( !initialized_ )
        {
            return;
        }
        initialized_ = false;
        ref_count_.store( 0 );
        if ( context_ != nullptr )
        {
            zmq_ctx_term( context_ );
            context_ = nullptr;
        }
    }

    [[nodiscard]] bool is_initialized() const override
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        return initialized_ && context_ != nullptr;
    }

    [[nodiscard]] BackendType type() const override
    {
        return BackendType::Zmq;
    }

    [[nodiscard]] const Config& get_config() const override
    {
        return config_;
    }

    [[nodiscard]] const char* backend_name() const override
    {
        return "zmq";
    }

    [[nodiscard]] ShmMode effective_shm_mode() const override
    {
        return ShmMode::Disabled;
    }

    [[nodiscard]] yyshm::ShmCapability shm_capability() const override
    {
        yyshm::ShmCapability cap;
        cap.backend = backend_name();
        return cap;
    }

    [[nodiscard]] yyshm::Provider* shm_provider() override
    {
        return nullptr;
    }

    std::unique_ptr<IPublisherBackend> create_publisher(
        const std::string& topic ) override;

    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic,
        Subscriber::MessageHandler handler ) override;

    std::unique_ptr<IRpcServerBackend> create_rpc_server(
        const std::string& service,
        std::function<std::string( const std::string& )> handler ) override;

    std::unique_ptr<IRpcClientBackend> create_rpc_client(
        const std::string& service ) override;

    [[nodiscard]] void* context() const { return context_; }

    void acquire()
    {
        ref_count_.fetch_add( 1, std::memory_order_relaxed );
    }

    void release()
    {
        ref_count_.fetch_sub( 1, std::memory_order_acq_rel );
    }

private:
    Config             config_;
    mutable std::mutex mutex_;
    void*              context_ = nullptr;
    std::atomic<int>   ref_count_{ 0 };
    bool               initialized_ = false;
};

/************************************************************************
 * @brief ZMQ 发布者（PUB）
 ************************************************************************/
class ZmqPublisherBackend final : public IPublisherBackend
{
public:
    ~ZmqPublisherBackend() override { shutdown(); }

    bool initialize( ZmqBackend* backend, const std::string& /*topic*/ )
    {
        if ( backend == nullptr || !backend->is_initialized() )
        {
            return false;
        }
        backend_ = backend;
        socket_  = zmq_socket( backend->context(), ZMQ_PUB );
        if ( socket_ == nullptr )
        {
            return false;
        }
        const std::string endpoint = to_zmq_endpoint(
            backend->get_config().listen_endpoint, "tcp://*:5555" );
        if ( zmq_bind( socket_, endpoint.c_str() ) != 0 )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
            return false;
        }
        backend->acquire();
        return true;
    }

    bool publish( const void* data, std::size_t size ) override
    {
        if ( socket_ == nullptr )
        {
            return false;
        }
        std::lock_guard<std::mutex> lk( mutex_ );
        if ( zmq_send( socket_, data, size, 0 ) < 0 )
        {
            return false;
        }
        published_.fetch_add( 1, std::memory_order_relaxed );
        return true;
    }

    bool publish( ShmBuffer&& buffer ) override
    {
        if ( !buffer.valid() )
        {
            return false;
        }
        if ( !publish( buffer.data(), buffer.size() ) )
        {
            return false;
        }
        shm_published_.fetch_add( 1, std::memory_order_relaxed );
        return true;
    }

    void shutdown() override
    {
        if ( socket_ != nullptr )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
        }
        if ( backend_ != nullptr )
        {
            backend_->release();
            backend_ = nullptr;
        }
    }

    bool allocate_shm( std::size_t,
                       ShmBuffer&,
                       std::string* err ) override
    {
        alloc_failures_.fetch_add( 1, std::memory_order_relaxed );
        if ( err != nullptr )
        {
            *err = "zmq: shared memory not supported";
        }
        return false;
    }

    [[nodiscard]] std::size_t shm_threshold() const override { return 0; }

    [[nodiscard]] std::uint64_t published_count() const override
    {
        return published_.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t shm_published_count() const override
    {
        return shm_published_.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t alloc_failures() const override
    {
        return alloc_failures_.load( std::memory_order_relaxed );
    }

private:
    ZmqBackend*             backend_ = nullptr;
    void*                   socket_  = nullptr;
    std::mutex              mutex_;
    std::atomic<std::uint64_t> published_{ 0 };
    std::atomic<std::uint64_t> shm_published_{ 0 };
    std::atomic<std::uint64_t> alloc_failures_{ 0 };
};

/************************************************************************
 * @brief ZMQ 订阅者（SUB + 接收线程）
 ************************************************************************/
class ZmqSubscriberBackend final : public ISubscriberBackend
{
public:
    ~ZmqSubscriberBackend() override { shutdown(); }

    bool initialize( ZmqBackend* backend,
                     const std::string& /*topic*/,
                     Subscriber::MessageHandler handler )
    {
        if ( backend == nullptr || !backend->is_initialized() || !handler )
        {
            return false;
        }
        backend_ = backend;
        handler_ = std::move( handler );
        socket_  = zmq_socket( backend->context(), ZMQ_SUB );
        if ( socket_ == nullptr )
        {
            return false;
        }
        zmq_setsockopt( socket_, ZMQ_SUBSCRIBE, "", 0 );

        // 让 recv 周期醒来检查 stop_，避免 shutdown 时 join 阻塞
        int recv_timeout_ms = 100;
        zmq_setsockopt( socket_,
                        ZMQ_RCVTIMEO,
                        &recv_timeout_ms,
                        sizeof( recv_timeout_ms ) );

        const std::string endpoint = to_zmq_endpoint(
            backend->get_config().connect_endpoint, "tcp://127.0.0.1:5555" );
        if ( zmq_connect( socket_, endpoint.c_str() ) != 0 )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
            return false;
        }

        backend->acquire();
        worker_ = std::thread( [ this ] { run(); } );
        return true;
    }

    void shutdown() override
    {
        stop_.store( true, std::memory_order_release );
        if ( socket_ != nullptr )
        {
            // 让阻塞中的 zmq_msg_recv 立即返回
            int linger = 0;
            zmq_setsockopt( socket_, ZMQ_LINGER, &linger, sizeof( linger ) );
        }
        if ( worker_.joinable() )
        {
            worker_.join();
        }
        if ( socket_ != nullptr )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
        }
        if ( backend_ != nullptr )
        {
            backend_->release();
            backend_ = nullptr;
        }
    }

    [[nodiscard]] std::uint64_t received_count() const override
    {
        return received_.load( std::memory_order_relaxed );
    }
    [[nodiscard]] std::uint64_t shm_received_count() const override
    {
        return 0;
    }
    [[nodiscard]] std::uint64_t attach_failures() const override { return 0; }
    [[nodiscard]] std::uint64_t duplicate_dropped() const override
    {
        return 0;
    }

private:
    void run()
    {
        while ( !stop_.load( std::memory_order_acquire ) )
        {
            zmq_msg_t msg;
            zmq_msg_init( &msg );
            const int n = zmq_msg_recv( &msg, socket_, 0 );
            if ( n >= 0 )
            {
                Message message = Message::make_copy(
                    zmq_msg_data( &msg ),
                    static_cast<std::size_t>( n ),
                    "zmq" );
                zmq_msg_close( &msg );
                received_.fetch_add( 1, std::memory_order_relaxed );
                if ( handler_ )
                {
                    handler_( message );
                }
            }
            else
            {
                zmq_msg_close( &msg );
                if ( errno == ETERM || errno == EINTR )
                {
                    break;
                }
                // EAGAIN/ETIMEDOUT：回到循环顶部检查 stop_
            }
        }
    }

    ZmqBackend*                backend_ = nullptr;
    Subscriber::MessageHandler handler_;
    void*                      socket_ = nullptr;
    std::thread                worker_;
    std::atomic<bool>          stop_{ false };
    std::atomic<std::uint64_t> received_{ 0 };
};

/************************************************************************
 * @brief ZMQ RPC 服务端（REP + 处理线程）
 ************************************************************************/
class ZmqRpcServerBackend final : public IRpcServerBackend
{
public:
    ~ZmqRpcServerBackend() override { shutdown(); }

    bool initialize( ZmqBackend* backend,
                     const std::string& /*service*/,
                     std::function<std::string( const std::string& )> handler )
    {
        if ( backend == nullptr || !backend->is_initialized() || !handler )
        {
            return false;
        }
        backend_ = backend;
        handler_ = std::move( handler );
        socket_  = zmq_socket( backend->context(), ZMQ_REP );
        if ( socket_ == nullptr )
        {
            return false;
        }
        const std::string endpoint = to_zmq_endpoint(
            backend->get_config().rpc_listen_endpoint, "tcp://*:5556" );
        if ( zmq_bind( socket_, endpoint.c_str() ) != 0 )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
            return false;
        }

        // 让 recv 周期醒来检查 stop_，避免 shutdown 时 join 阻塞
        int recv_timeout_ms = 100;
        zmq_setsockopt( socket_,
                        ZMQ_RCVTIMEO,
                        &recv_timeout_ms,
                        sizeof( recv_timeout_ms ) );

        backend->acquire();
        worker_ = std::thread( [ this ] { run(); } );
        return true;
    }

    void shutdown() override
    {
        stop_.store( true, std::memory_order_release );
        if ( worker_.joinable() )
        {
            worker_.join();
        }
        if ( socket_ != nullptr )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
        }
        if ( backend_ != nullptr )
        {
            backend_->release();
            backend_ = nullptr;
        }
    }

private:
    void run()
    {
        while ( !stop_.load( std::memory_order_acquire ) )
        {
            zmq_msg_t msg;
            zmq_msg_init( &msg );
            const int n = zmq_msg_recv( &msg, socket_, 0 );
            if ( n < 0 )
            {
                zmq_msg_close( &msg );
                if ( errno == ETERM || errno == EINTR )
                {
                    break;
                }
                // EAGAIN/ETIMEDOUT：没有请求，回到顶部检查 stop_
                continue;
            }

            const std::string request(
                static_cast<const char*>( zmq_msg_data( &msg ) ),
                static_cast<std::size_t>( n ) );
            zmq_msg_close( &msg );

            std::string reply;
            try
            {
                reply = handler_ ? handler_( request ) : std::string{};
            }
            catch ( ... )
            {
                reply.clear();
            }
            zmq_send( socket_, reply.data(), reply.size(), 0 );
        }
    }

    ZmqBackend*             backend_ = nullptr;
    std::function<std::string( const std::string& )> handler_;
    void*                   socket_ = nullptr;
    std::thread             worker_;
    std::atomic<bool>       stop_{ false };
};

/************************************************************************
 * @brief ZMQ RPC 客户端（REQ）
 *
 * REQ/REP 必须严格一问一答，因此用互斥量串行化调用；
 * 异步调用通过工作线程复用同一套同步逻辑。
 ************************************************************************/
class ZmqRpcClientBackend final : public IRpcClientBackend
{
public:
    ~ZmqRpcClientBackend() override { shutdown(); }

    bool initialize( ZmqBackend* backend, const std::string& /*service*/ )
    {
        if ( backend == nullptr || !backend->is_initialized() )
        {
            return false;
        }
        backend_ = backend;
        socket_  = zmq_socket( backend->context(), ZMQ_REQ );
        if ( socket_ == nullptr )
        {
            return false;
        }
        const std::string endpoint = to_zmq_endpoint(
            backend->get_config().rpc_connect_endpoint,
            "tcp://127.0.0.1:5556" );
        if ( zmq_connect( socket_, endpoint.c_str() ) != 0 )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
            return false;
        }
        backend->acquire();
        return true;
    }

    std::string call( const std::string& request,
                      std::uint64_t      timeout_ms ) override
    {
        if ( socket_ == nullptr )
        {
            return {};
        }
        std::lock_guard<std::mutex> lk( mutex_ );

        const int timeout = static_cast<int>( timeout_ms );
        zmq_setsockopt( socket_, ZMQ_RCVTIMEO, &timeout, sizeof( timeout ) );
        zmq_setsockopt( socket_, ZMQ_SNDTIMEO, &timeout, sizeof( timeout ) );

        if ( zmq_send( socket_, request.data(), request.size(), 0 ) < 0 )
        {
            return {};
        }
        return recv_string( socket_ );
    }

    void call_async(
        const std::string& request,
        std::function<void( const std::string& )> reply_callback,
        std::uint64_t timeout_ms ) override
    {
        if ( !reply_callback )
        {
            return;
        }
        std::lock_guard<std::mutex> lk( workers_mutex_ );
        workers_.emplace_back(
            [ this, request, cb = std::move( reply_callback ), timeout_ms ]
            {
                std::string reply = call( request, timeout_ms );
                try
                {
                    cb( reply );
                }
                catch ( ... )
                {
                }
            } );
    }

    void shutdown() override
    {
        {
            std::lock_guard<std::mutex> lk( workers_mutex_ );
            for ( auto& worker : workers_ )
            {
                if ( worker.joinable() )
                {
                    worker.join();
                }
            }
            workers_.clear();
        }
        if ( socket_ != nullptr )
        {
            zmq_close( socket_ );
            socket_ = nullptr;
        }
        if ( backend_ != nullptr )
        {
            backend_->release();
            backend_ = nullptr;
        }
    }

private:
    ZmqBackend*             backend_ = nullptr;
    void*                   socket_  = nullptr;
    std::mutex              mutex_;
    std::mutex              workers_mutex_;
    std::vector<std::thread> workers_;
};

// ======================================================================
// 工厂实现
// ======================================================================
std::unique_ptr<IPublisherBackend> ZmqBackend::create_publisher(
    const std::string& topic )
{
    auto backend = std::make_unique<ZmqPublisherBackend>();
    if ( !backend->initialize( this, topic ) )
    {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<ISubscriberBackend> ZmqBackend::create_subscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler )
{
    auto backend = std::make_unique<ZmqSubscriberBackend>();
    if ( !backend->initialize( this, topic, std::move( handler ) ) )
    {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<IRpcServerBackend> ZmqBackend::create_rpc_server(
    const std::string& service,
    std::function<std::string( const std::string& )> handler )
{
    auto backend = std::make_unique<ZmqRpcServerBackend>();
    if ( !backend->initialize( this, service, std::move( handler ) ) )
    {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<IRpcClientBackend> ZmqBackend::create_rpc_client(
    const std::string& service )
{
    auto backend = std::make_unique<ZmqRpcClientBackend>();
    if ( !backend->initialize( this, service ) )
    {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<IBackendManager> create_zmq_backend( const Config& config )
{
    return std::make_unique<ZmqBackend>( config );
}

}  // namespace yymw

#endif  // YYMW_HAS_ZMQ
