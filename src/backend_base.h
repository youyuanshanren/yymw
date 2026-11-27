#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "yyshm/protocol.h"
#include "yymw/config.h"
#include "yymw/message.h"
#include "yymw/shm_buffer.h"
#include "yymw/subscriber.h"

namespace yyshm {
class Provider;
}  // namespace yyshm

namespace yymw {

class IPublisherBackend;
class ISubscriberBackend;
class IRpcServerBackend;
class IRpcClientBackend;

/************************************************************************
 * @brief 后端管理器接口 — 生命周期与组件工厂
 ************************************************************************/
class IBackendManager
{
public:
    virtual ~IBackendManager() = default;

    virtual bool initialize() = 0;
    virtual void shutdown() = 0;

    [[nodiscard]] virtual bool is_initialized() const = 0;
    [[nodiscard]] virtual BackendType type() const = 0;
    [[nodiscard]] virtual const Config& get_config() const = 0;

    /// 实际使用的 zenoh 后端名
    [[nodiscard]] virtual const char* backend_name() const = 0;

    /// 实际生效的 SHM 模式
    [[nodiscard]] virtual ShmMode effective_shm_mode() const = 0;

    /// 本节点 SHM 能力
    [[nodiscard]] virtual yyshm::ShmCapability shm_capability() const = 0;

    /// External 模式的分配器；Native/Disabled 返回 nullptr
    [[nodiscard]] virtual yyshm::Provider* shm_provider() = 0;

    virtual std::unique_ptr<IPublisherBackend> create_publisher(
        const std::string& topic ) = 0;

    virtual std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic,
        Subscriber::MessageHandler handler ) = 0;

    virtual std::unique_ptr<IRpcServerBackend> create_rpc_server(
        const std::string& service,
        std::function<std::string( const std::string& )> handler ) = 0;

    virtual std::unique_ptr<IRpcClientBackend> create_rpc_client(
        const std::string& service ) = 0;

    static std::unique_ptr<IBackendManager> create( BackendType type,
                                                    const Config& config );
};

/************************************************************************
 * @brief 后端工厂注册表
 *
 * 把「配置里的后端名 → 具体后端实现」从 switch 解耦：
 *   - 内置后端在首次 create() 时注册；
 *   - 新增后端（如 NNG）只需实现 IBackendManager 并调用
 *     register_backend()，Middleware / 应用层零改动；
 *   - 未注册的后端自动回退到 Zenoh。
 ************************************************************************/
using BackendFactory =
    std::function<std::unique_ptr<IBackendManager>( const Config& )>;

class BackendRegistry
{
public:
    static BackendRegistry& instance();

    void register_backend( BackendType type, BackendFactory factory );

    [[nodiscard]] bool contains( BackendType type ) const;
    [[nodiscard]] std::vector<BackendType> types() const;

    std::unique_ptr<IBackendManager> create( BackendType type,
                                             const Config& config ) const;

private:
    mutable std::mutex                              mutex_;
    std::unordered_map<BackendType, BackendFactory> factories_;
};

/************************************************************************
 * @brief 发布者后端
 ************************************************************************/
class IPublisherBackend
{
public:
    virtual ~IPublisherBackend() = default;

    virtual bool publish( const void* data, std::size_t size ) = 0;
    virtual bool publish( ShmBuffer&& buffer ) = 0;
    virtual void shutdown() = 0;

    /// 供 Publisher::borrow() 使用；失败时调用方回退到堆缓冲
    virtual bool allocate_shm( std::size_t size,
                               ShmBuffer& out,
                               std::string* err ) = 0;
    [[nodiscard]] virtual std::size_t shm_threshold() const = 0;

    [[nodiscard]] virtual std::uint64_t published_count() const = 0;
    [[nodiscard]] virtual std::uint64_t shm_published_count() const = 0;
    [[nodiscard]] virtual std::uint64_t alloc_failures() const = 0;
};

/************************************************************************
 * @brief 订阅者后端
 ************************************************************************/
class ISubscriberBackend
{
public:
    virtual ~ISubscriberBackend() = default;

    virtual void shutdown() = 0;

    [[nodiscard]] virtual std::uint64_t received_count() const = 0;
    [[nodiscard]] virtual std::uint64_t shm_received_count() const = 0;
    [[nodiscard]] virtual std::uint64_t attach_failures() const = 0;
    [[nodiscard]] virtual std::uint64_t duplicate_dropped() const = 0;
};

/************************************************************************
 * @brief RPC 后端（骨架，沿用 libmw 语义）
 ************************************************************************/
class IRpcServerBackend
{
public:
    virtual ~IRpcServerBackend() = default;
    virtual void shutdown() = 0;
};

class IRpcClientBackend
{
public:
    virtual ~IRpcClientBackend() = default;
    virtual std::string call( const std::string& request,
                              std::uint64_t timeout_ms = 10000 ) = 0;
    virtual void call_async(
        const std::string& request,
        std::function<void( const std::string& )> reply,
        std::uint64_t timeout_ms = 10000 ) = 0;
    virtual void shutdown() = 0;
};

}  // namespace yymw
