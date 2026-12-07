/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   注入的自定义传输后端：外部构造时已自带配置，这里只负责启停
 * @file    middleware.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/middleware.h"

#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yymw/backend.h"
#include "yymw/config_loader.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_server.h"
#if defined( YYMW_TRANSPORT_NNG )
#include "../backend/nng/nng_backend.h"
#else
#include "../backend/core/core_backend.h"
#endif

namespace yymw {

struct Middleware::Impl
{
    std::unique_ptr<IBackendManager> custom_backend;
    Config config;
    std::unique_ptr<IBackendManager> backend;
    bool initialized = false;
    mutable std::mutex mutex;
};

Middleware::Middleware()
    : pimpl_( std::make_unique<Impl>() )
{
}

Middleware::Middleware( std::unique_ptr<IBackendManager> custom_backend )
    : pimpl_( std::make_unique<Impl>() )
{
    pimpl_->custom_backend = std::move( custom_backend );
}

Middleware::~Middleware()
{
    try
    {
        shutdown();
    }
    catch ( ... )
    {
    }
}

Middleware::Middleware( Middleware&& ) noexcept            = default;
Middleware& Middleware::operator=( Middleware&& ) noexcept = default;

bool Middleware::initialize( const Config& config )
{
    std::lock_guard<std::mutex> lk( pimpl_->mutex );
    if ( pimpl_->initialized )
    {
        return true;
    }

    pimpl_->config = config;
    if ( pimpl_->custom_backend )
    {
        // 注入的自定义传输后端：外部构造时已自带配置，这里只负责启停
        pimpl_->backend = std::move( pimpl_->custom_backend );
    }
    else
    {
        // 默认后端：自研网络层（DESIGN 取代 zenoh/nng）。
#if defined( YYMW_TRANSPORT_NNG )
        pimpl_->backend = create_nng_backend( config );
#else
        pimpl_->backend = create_core_backend( config );
#endif
    }
    if ( !pimpl_->backend || !pimpl_->backend->initialize() )
    {
        pimpl_->backend.reset();
        return false;
    }

    pimpl_->initialized = true;
    return true;
}

bool Middleware::initialize( const std::string& config_file )
{
    Config config = Config::create_default();
    std::string err;
    if ( !load_config_file( config_file, config, &err ) )
    {
        return false;
    }
    config.config_file = config_file;
    return initialize( config );
}

void Middleware::shutdown()
{
    std::lock_guard<std::mutex> lk( pimpl_->mutex );
    if ( pimpl_->backend )
    {
        // 幂等 shutdown；backend 对象保留到 Middleware 析构时释放。
        // 不在此处 reset：组件（Publisher/Subscriber/Rpc*）持有后端裸指针，
        // 若用户在 mw shutdown 后才 shutdown 组件，悬空指针会 UAF（实测教训）。
        pimpl_->backend->shutdown();
    }
    pimpl_->initialized = false;
}

bool Middleware::is_initialized() const
{
    std::lock_guard<std::mutex> lk( pimpl_->mutex );
    return pimpl_->initialized && pimpl_->backend
           && pimpl_->backend->is_initialized();
}

const Config& Middleware::get_config() const
{
    return pimpl_->config;
}

ShmMode Middleware::effective_shm_mode() const
{
    return pimpl_->backend ? pimpl_->backend->effective_shm_mode()
                           : ShmMode::Disabled;
}

yyshm::ShmCapability Middleware::shm_capability() const
{
    return pimpl_->backend ? pimpl_->backend->shm_capability()
                           : yyshm::ShmCapability {};
}

const char* Middleware::backend_name() const
{
    return pimpl_->backend ? pimpl_->backend->backend_name() : "none";
}

std::unique_ptr<Publisher> Middleware::create_publisher(
    const std::string& topic )
{
    if ( !is_initialized() )
    {
        return nullptr;
    }
    auto backend = pimpl_->backend->create_publisher( topic );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<Publisher>(
        new Publisher( std::move( backend ), pimpl_->config.chunked ) );
}

std::unique_ptr<Subscriber> Middleware::create_subscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler,
    const std::string& connect_endpoint )
{
    if ( !is_initialized() )
    {
        return nullptr;
    }
    // 先构造 Subscriber（持有重组机与用户回调），再把后端回调路由到
    // Subscriber::on_backend_message：自动分块消息在此重组为完整帧后
    // 回调业务，普通消息直接透传。
    auto sub = std::unique_ptr<Subscriber>(
        new Subscriber( pimpl_->config.chunked, std::move( handler ) ) );
    auto backend = pimpl_->backend->create_subscriber(
        topic,
        [ raw = sub.get() ]( const Message& m )
        { raw->on_backend_message( m ); },
        connect_endpoint );
    if ( !backend )
    {
        return nullptr;
    }
    sub->set_backend( std::move( backend ) );
    return sub;
}

std::unique_ptr<Subscriber> Middleware::create_subscriber(
    const std::string& topic,
    Subscriber::LegacyHandler handler,
    const std::string& connect_endpoint )
{
    auto wrapped = [ h = std::move( handler ) ]( const Message& msg )
    {
        if ( h )
        {
            h( static_cast<const std::uint8_t*>( msg.data() ),
               msg.size(),
               msg.sender() );
        }
    };
    return create_subscriber( topic, std::move( wrapped ), connect_endpoint );
}

std::unique_ptr<RpcServer> Middleware::create_rpc_server(
    const std::string& service,
    std::function<std::string( const std::string& )> handler )
{
    if ( !is_initialized() )
    {
        return nullptr;
    }
    auto backend =
        pimpl_->backend->create_rpc_server( service, std::move( handler ) );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<RpcServer>( new RpcServer( std::move( backend ) ) );
}

std::unique_ptr<RpcClient> Middleware::create_rpc_client(
    const std::string& service )
{
    if ( !is_initialized() )
    {
        return nullptr;
    }
    auto backend = pimpl_->backend->create_rpc_client( service );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<RpcClient>( new RpcClient( std::move( backend ) ) );
}

bool Middleware::enable_discovery( const std::string& metadata,
                                   PeerAliveHandler on_alive,
                                   PeerDeadHandler on_dead )
{
    // 发现/握手/掉线判定属于传输层职责，整体委托给后端；后端不支持则返回 false
    // （zenoh：TODO(P2) 接入 LivelinessToken + LivelinessSubscriber）。
    return is_initialized()
           && pimpl_->backend->enable_discovery(
               metadata, std::move( on_alive ), std::move( on_dead ) );
}

bool Middleware::enable_discovery(
    std::function<void( const std::string& )> on_alive,
    std::function<void( const std::string& )> on_dead )
{
    return enable_discovery(
        std::string(),
        [ on_alive ]( const PeerInfo& p )
        {
            if ( on_alive )
            {
                on_alive( p.node_id );
            }
        },
        [ on_dead ]( const PeerInfo& p )
        {
            if ( on_dead )
            {
                on_dead( p.node_id );
            }
        } );
}

bool Middleware::update_discovery_metadata( const std::string& metadata )
{
    return is_initialized()
           && pimpl_->backend->update_discovery_metadata( metadata );
}

void Middleware::disable_discovery()
{
    if ( pimpl_->backend )
    {
        pimpl_->backend->disable_discovery();
    }
}

bool Middleware::set_peer_event_callback( PeerEventCallback cb )
{
    if ( !is_initialized() || !pimpl_->backend )
    {
        return false;
    }
    return pimpl_->backend->set_peer_event_callback( std::move( cb ) );
}

bool Middleware::flush( int timeout_ms )
{
    return pimpl_->backend ? pimpl_->backend->flush( timeout_ms ) : false;
}

NodeStats Middleware::stats() const
{
    return pimpl_->backend ? pimpl_->backend->stats() : NodeStats {};
}

std::vector<LocalNodeInfo> Middleware::local_nodes() const
{
    return pimpl_->backend ? pimpl_->backend->local_nodes()
                           : std::vector<LocalNodeInfo> {};
}

// ======================================================================
// MiddlewareFactory
// ======================================================================

std::mutex& MiddlewareFactory::mutex()
{
    static std::mutex m;
    return m;
}

std::unordered_map<std::string, std::unique_ptr<Middleware>>&
MiddlewareFactory::instances()
{
    static std::unordered_map<std::string, std::unique_ptr<Middleware>> map;
    return map;
}

Middleware& MiddlewareFactory::get_or_create( const std::string& name )
{
    return get_or_create( name, nullptr );
}

Middleware& MiddlewareFactory::get_or_create(
    const std::string& name,
    std::unique_ptr<IBackendManager> backend )
{
    std::lock_guard<std::mutex> lk( mutex() );
    auto& map = instances();
    auto it   = map.find( name );
    if ( it != map.end() )
    {
        // 实例已存在：忽略传入的 backend（调用方可用 has() 先检查）
        return *it->second;
    }
    auto middleware =
        std::unique_ptr<Middleware>( new Middleware( std::move( backend ) ) );
    auto& ref = *middleware;
    map.emplace( name, std::move( middleware ) );
    return ref;
}

void MiddlewareFactory::shutdown( const std::string& name )
{
    std::lock_guard<std::mutex> lk( mutex() );
    auto& map = instances();
    auto it   = map.find( name );
    if ( it != map.end() )
    {
        it->second->shutdown();
        map.erase( it );
    }
}

void MiddlewareFactory::shutdown_all()
{
    std::lock_guard<std::mutex> lk( mutex() );
    auto& map = instances();
    for ( auto& kv : map )
    {
        kv.second->shutdown();
    }
    map.clear();
}

bool MiddlewareFactory::has( const std::string& name )
{
    std::lock_guard<std::mutex> lk( mutex() );
    return instances().count( name ) != 0;
}

}  // namespace yymw
