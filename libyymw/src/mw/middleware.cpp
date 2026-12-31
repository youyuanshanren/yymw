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
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_server.h"
#include "../backend/core/core_backend.h"

namespace yymw {

struct Middleware::Impl
{
    std::unique_ptr<IBackendManager> custom_backend;
    Config config;
    std::unique_ptr<IBackendManager> backend;
    std::shared_ptr<LocalBus> local_bus;
    ErrorInfo last_error;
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
    std::shared_ptr<LocalBus> stale_bus;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk( pimpl_->mutex );
        if ( pimpl_->initialized )
        {
            return true;
        }

        pimpl_->config = config;
        if ( pimpl_->local_bus && !config.inproc.enabled )
        {
            stale_bus = std::move( pimpl_->local_bus );
        }
        if ( pimpl_->custom_backend )
        {
            // 注入的自定义传输后端：外部构造时已自带配置，这里只负责启停
            pimpl_->backend = std::move( pimpl_->custom_backend );
        }
        else
        {
            // 默认后端：自研网络层（DESIGN §4）。
            pimpl_->backend = createCoreBackend( config );
        }
        if ( !pimpl_->backend || !pimpl_->backend->initialize() )
        {
            // 必须在 backend.reset() 前拷出结构化错误
            if ( pimpl_->backend )
            {
                pimpl_->last_error = pimpl_->backend->lastError();
                if ( pimpl_->last_error.ok() )
                {
                    pimpl_->last_error = { ErrorCode::MiddlewareError,
                                           "backend initialize failed" };
                }
            }
            else
            {
                pimpl_->last_error = { ErrorCode::MiddlewareError,
                                       "backend create failed" };
            }
            pimpl_->backend.reset();
            ok = false;
        }
        else
        {
            pimpl_->last_error = {};
            pimpl_->initialized = true;
            ok = true;
        }
    }
    if ( stale_bus )
    {
        stale_bus->close();
    }
    return ok;
}

void Middleware::shutdown()
{
    std::shared_ptr<LocalBus> bus;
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
        pimpl_->last_error = {};
        bus = std::move( pimpl_->local_bus );
    }
    if ( bus )
    {
        bus->close();
    }
}

bool Middleware::isInitialized() const
{
    std::lock_guard<std::mutex> lk( pimpl_->mutex );
    return pimpl_->initialized && pimpl_->backend
           && pimpl_->backend->isInitialized();
}

ErrorInfo Middleware::lastError() const
{
    std::lock_guard<std::mutex> lk( pimpl_->mutex );
    return pimpl_->last_error;
}

const Config& Middleware::getConfig() const
{
    return pimpl_->config;
}

std::shared_ptr<LocalBus> Middleware::localBus() const
{
    std::lock_guard<std::mutex> lk( pimpl_->mutex );
    if ( !pimpl_->config.inproc.enabled )
    {
        return nullptr;
    }
    if ( !pimpl_->local_bus )
    {
        pimpl_->local_bus =
            std::make_shared<LocalBus>( pimpl_->config.inproc );
    }
    return pimpl_->local_bus;
}

TypedPublisherContext Middleware::makeTypedPublisherContext(
    const std::string& topic,
    bool allow_byte,
    PubScope scope )
{
    TypedPublisherContext ctx;
    // scope 缺 InProc 位：无本地总线（类型化发布必须挂 LocalBus）。
    if ( !hasScope( scope, PubScope::InProc ) )
    {
        return ctx;
    }
    ctx.bus = localBus();
    if ( !ctx.bus )
    {
        return ctx;
    }
    ctx.local_only = true;
    // scope 含 Host/Remote 位且允许走后端时接字节发布器。
    const bool want_byte_scope = hasScope( scope, PubScope::Host )
                                  || hasScope( scope, PubScope::Remote );
    if ( allow_byte && want_byte_scope && isInitialized() )
    {
        ctx.byte_publisher = createPublisher( topic, scope );
        if ( ctx.byte_publisher )
        {
            ctx.backend    = pimpl_->backend.get();
            ctx.local_only = false;
        }
    }
    return ctx;
}

std::shared_ptr<void> Middleware::startRemoteTypedBridge(
    const std::string& pattern,
    std::function<void( const Message& )> on_message )
{
    if ( !isInitialized() || !pimpl_->backend )
    {
        return nullptr;
    }
    // 先构造 Subscriber（持有分块重组机与类型化解码回调），再让后端
    // remote-only 订阅回调路由到 Subscriber::onBackendMessage。
    auto sub = std::unique_ptr<Subscriber>(
        new Subscriber( pimpl_->config.chunked, std::move( on_message ) ) );
    auto backend = pimpl_->backend->createRemoteSubscriber(
        pattern,
        [ raw = sub.get() ]( const Message& m )
        { raw->onBackendMessage( m ); } );
    if ( !backend )
    {
        return nullptr;
    }
    sub->setBackend( std::move( backend ) );
    std::shared_ptr<Subscriber> shared( std::move( sub ) );
    return shared;
}

ShmMode Middleware::effectiveShmMode() const
{
    return pimpl_->backend ? pimpl_->backend->effectiveShmMode()
                           : ShmMode::Disabled;
}

yyshm::ShmCapability Middleware::shmCapability() const
{
    return pimpl_->backend ? pimpl_->backend->shmCapability()
                           : yyshm::ShmCapability {};
}

const char* Middleware::backendName() const
{
    return pimpl_->backend ? pimpl_->backend->backendName() : "none";
}

std::unique_ptr<Publisher> Middleware::createPublisher(
    const std::string& topic,
    PubScope scope )
{
    if ( !isInitialized() )
    {
        return nullptr;
    }
    // 后端识别 scope（core 后端覆写；自定义后端默认忽略，行为不变）。
    auto backend = pimpl_->backend->createPublisher( topic, scope );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<Publisher>(
        new Publisher( std::move( backend ), pimpl_->config.chunked ) );
}

std::unique_ptr<Subscriber> Middleware::createSubscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler,
    const std::string& connect_endpoint )
{
    if ( !isInitialized() )
    {
        return nullptr;
    }
    // 先构造 Subscriber（持有重组机与用户回调），再把后端回调路由到
    // Subscriber::on_backend_message：自动分块消息在此重组为完整帧后
    // 回调业务，普通消息直接透传。
    auto sub = std::unique_ptr<Subscriber>(
        new Subscriber( pimpl_->config.chunked, std::move( handler ) ) );
    auto backend = pimpl_->backend->createSubscriber(
        topic,
        [ raw = sub.get() ]( const Message& m )
        { raw->onBackendMessage( m ); },
        connect_endpoint );
    if ( !backend )
    {
        return nullptr;
    }
    sub->setBackend( std::move( backend ) );
    return sub;
}

std::unique_ptr<Subscriber> Middleware::createSubscriber(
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
    return createSubscriber( topic, std::move( wrapped ), connect_endpoint );
}

std::unique_ptr<RpcServer> Middleware::createRpcServer(
    const std::string& service,
    std::function<std::string( const std::string& )> handler )
{
    if ( !isInitialized() )
    {
        return nullptr;
    }
    auto backend =
        pimpl_->backend->createRpcServer( service, std::move( handler ) );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<RpcServer>( new RpcServer( std::move( backend ) ) );
}

std::unique_ptr<RpcClient> Middleware::createRpcClient(
    const std::string& service )
{
    if ( !isInitialized() )
    {
        return nullptr;
    }
    auto backend = pimpl_->backend->createRpcClient( service );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<RpcClient>( new RpcClient( std::move( backend ) ) );
}

bool Middleware::enableDiscovery( const std::string& metadata,
                                   PeerAliveHandler on_alive,
                                   PeerDeadHandler on_dead )
{
    // 发现/握手/掉线判定属于传输层职责，整体委托给后端；后端不支持则返回 false
    return isInitialized()
           && pimpl_->backend->enableDiscovery(
               metadata, std::move( on_alive ), std::move( on_dead ) );
}

bool Middleware::enableDiscovery(
    std::function<void( const std::string& )> on_alive,
    std::function<void( const std::string& )> on_dead )
{
    return enableDiscovery(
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

bool Middleware::updateDiscoveryMetadata( const std::string& metadata )
{
    return isInitialized()
           && pimpl_->backend->updateDiscoveryMetadata( metadata );
}

void Middleware::disableDiscovery()
{
    if ( pimpl_->backend )
    {
        pimpl_->backend->disableDiscovery();
    }
}

bool Middleware::setPeerEventCallback( PeerEventCallback cb )
{
    if ( !isInitialized() || !pimpl_->backend )
    {
        return false;
    }
    return pimpl_->backend->setPeerEventCallback( std::move( cb ) );
}

bool Middleware::flush( int timeout_ms )
{
    return pimpl_->backend ? pimpl_->backend->flush( timeout_ms ) : false;
}

NodeStats Middleware::stats() const
{
    return pimpl_->backend ? pimpl_->backend->stats() : NodeStats {};
}

std::vector<LocalNodeInfo> Middleware::localNodes() const
{
    return pimpl_->backend ? pimpl_->backend->localNodes()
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

Middleware& MiddlewareFactory::getOrCreate( const std::string& name )
{
    return getOrCreate( name, nullptr );
}

Middleware& MiddlewareFactory::getOrCreate(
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

void MiddlewareFactory::shutdownAll()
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
