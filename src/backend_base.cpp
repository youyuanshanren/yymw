#include "backend_base.h"

#include <mutex>

#include "backend/zenoh/zenoh_backend.h"
#include "backend/zmq/zmq_backend.h"

namespace yymw {
namespace {

/************************************************************************
 * @brief 注册所有内置后端
 *
 * 在这里集中引用各后端的工厂符号，避免静态库链接时把只被注册表
 * 间接引用的目标文件裁掉（static lib 的经典陷阱）。
 ************************************************************************/
void register_builtin_backends()
{
    auto& registry = BackendRegistry::instance();

    registry.register_backend( BackendType::Zenoh, create_zenoh_backend );

#if defined( YYMW_HAS_ZMQ )
    registry.register_backend( BackendType::Zmq, create_zmq_backend );
#endif
}

}  // namespace

BackendRegistry& BackendRegistry::instance()
{
    static BackendRegistry registry;
    return registry;
}

void BackendRegistry::register_backend( BackendType type,
                                        BackendFactory factory )
{
    std::lock_guard<std::mutex> lk( mutex_ );
    factories_[type] = std::move( factory );
}

bool BackendRegistry::contains( BackendType type ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    return factories_.find( type ) != factories_.end();
}

std::vector<BackendType> BackendRegistry::types() const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    std::vector<BackendType> out;
    out.reserve( factories_.size() );
    for ( const auto& kv : factories_ )
    {
        out.push_back( kv.first );
    }
    return out;
}

std::unique_ptr<IBackendManager> BackendRegistry::create(
    BackendType type,
    const Config& config ) const
{
    BackendFactory factory;
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        auto it = factories_.find( type );
        if ( it == factories_.end() )
        {
            return nullptr;
        }
        factory = it->second;
    }
    return factory ? factory( config ) : nullptr;
}

std::unique_ptr<IBackendManager> IBackendManager::create( BackendType type,
                                                          const Config& config )
{
    static std::once_flag once;
    std::call_once( once, register_builtin_backends );

    auto& registry = BackendRegistry::instance();

    if ( auto backend = registry.create( type, config ) )
    {
        return backend;
    }

    // 请求的后端未编译进来（如未安装 libzmq）：自动收敛到 Zenoh，
    // 保证应用层只换配置文件也不会初始化失败。
    if ( type != BackendType::Zenoh )
    {
        return registry.create( BackendType::Zenoh, config );
    }
    return nullptr;
}

}  // namespace yymw
