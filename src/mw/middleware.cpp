#include "yymw/middleware.h"

#include <mutex>
#include <string>
#include <unordered_map>

#include "../backend_base.h"
#include "yymw/config_loader.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_server.h"

namespace yymw {

struct Middleware::Impl
{
    BackendType backend_type = BackendType::Zenoh;
    Config      config;
    std::unique_ptr<IBackendManager> backend;
    bool initialized = false;
    mutable std::mutex mutex;
};

Middleware::Middleware( BackendType backend )
    : pimpl_( std::make_unique<Impl>() )
{
    pimpl_->backend_type = backend;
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

    pimpl_->config       = config;
    pimpl_->backend_type = config.backend;
    pimpl_->backend = IBackendManager::create( config.backend, config );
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
    Config      config = Config::create_default();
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
        pimpl_->backend->shutdown();
        pimpl_->backend.reset();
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

BackendType Middleware::get_backend_type() const
{
    return pimpl_->backend_type;
}

ShmMode Middleware::effective_shm_mode() const
{
    return pimpl_->backend ? pimpl_->backend->effective_shm_mode()
                           : ShmMode::Disabled;
}

yyshm::ShmCapability Middleware::shm_capability() const
{
    return pimpl_->backend ? pimpl_->backend->shm_capability()
                           : yyshm::ShmCapability{};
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
        new Publisher( std::move( backend ) ) );
}

std::unique_ptr<Subscriber> Middleware::create_subscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler )
{
    if ( !is_initialized() )
    {
        return nullptr;
    }
    auto backend =
        pimpl_->backend->create_subscriber( topic, std::move( handler ) );
    if ( !backend )
    {
        return nullptr;
    }
    return std::unique_ptr<Subscriber>(
        new Subscriber( std::move( backend ) ) );
}

std::unique_ptr<Subscriber> Middleware::create_subscriber(
    const std::string& topic,
    Subscriber::LegacyHandler handler )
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
    return create_subscriber( topic, std::move( wrapped ) );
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
    return std::unique_ptr<RpcServer>(
        new RpcServer( std::move( backend ) ) );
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
    return std::unique_ptr<RpcClient>(
        new RpcClient( std::move( backend ) ) );
}

bool Middleware::enable_discovery(
    std::function<void( const std::string& )>,
    std::function<void( const std::string& )> )
{
    // TODO(P2): 接入 Zenoh LivelinessToken + LivelinessSubscriber
    return false;
}

void Middleware::disable_discovery() {}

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

Middleware& MiddlewareFactory::get_or_create( const std::string& name,
                                              BackendType backend )
{
    std::lock_guard<std::mutex> lk( mutex() );
    auto& map = instances();
    auto it   = map.find( name );
    if ( it != map.end() )
    {
        return *it->second;
    }
    auto middleware = std::unique_ptr<Middleware>( new Middleware( backend ) );
    auto& ref       = *middleware;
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
