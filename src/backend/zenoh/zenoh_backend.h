#pragma once

#include <memory>
#include <string>

#include "../../backend_base.h"

namespace zenoh {
class Session;
}  // namespace zenoh

namespace yymw {

class ShmStrategy;
class ZenohBackend;

/************************************************************************
 * @brief Zenoh 后端
 *
 * 同一份源码分别以 ZENOHCXX_ZENOHC / ZENOHCXX_ZENOHPICO 编译：
 *   - 公共部分只使用 zenoh-cpp 标准 API；
 *   - 原生 SHM 代码由宏隔离，pico 下不编译。
 ************************************************************************/
class ZenohBackend final : public IBackendManager
{
public:
    explicit ZenohBackend( const Config& config );
    ~ZenohBackend() override;

    ZenohBackend( const ZenohBackend& )            = delete;
    ZenohBackend& operator=( const ZenohBackend& ) = delete;

    bool initialize() override;
    void shutdown() override;

    [[nodiscard]] bool is_initialized() const override;
    [[nodiscard]] BackendType type() const override;
    [[nodiscard]] const Config& get_config() const override;

    [[nodiscard]] const char* backend_name() const override;
    [[nodiscard]] ShmMode effective_shm_mode() const override;
    [[nodiscard]] yyshm::ShmCapability shm_capability() const override;
    [[nodiscard]] yyshm::Provider* shm_provider() override;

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

    // ------------------------------------------------------------------
    // 供内部 publisher/subscriber 使用
    // ------------------------------------------------------------------
    [[nodiscard]] zenoh::Session* session();
    [[nodiscard]] ShmStrategy* shm_strategy();
    void acquire();
    void release();

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

// ======================================================================
// 内部组件实现（不对外暴露）
// ======================================================================

class ZenohPublisherBackend final : public IPublisherBackend
{
public:
    ZenohPublisherBackend();
    ~ZenohPublisherBackend() override;

    bool initialize( ZenohBackend* backend, const std::string& topic );

    bool publish( const void* data, std::size_t size ) override;
    bool publish( ShmBuffer&& buffer ) override;
    void shutdown() override;

    bool allocate_shm( std::size_t size,
                       ShmBuffer& out,
                       std::string* err ) override;
    [[nodiscard]] std::size_t shm_threshold() const override;

    [[nodiscard]] std::uint64_t published_count() const override;
    [[nodiscard]] std::uint64_t shm_published_count() const override;
    [[nodiscard]] std::uint64_t alloc_failures() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

class ZenohSubscriberBackend final : public ISubscriberBackend
{
public:
    ZenohSubscriberBackend();
    ~ZenohSubscriberBackend() override;

    bool initialize( ZenohBackend* backend,
                     const std::string& topic,
                     Subscriber::MessageHandler handler );

    void shutdown() override;

    [[nodiscard]] std::uint64_t received_count() const override;
    [[nodiscard]] std::uint64_t shm_received_count() const override;
    [[nodiscard]] std::uint64_t attach_failures() const override;
    [[nodiscard]] std::uint64_t duplicate_dropped() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

/************************************************************************
 * @brief Zenoh RPC 服务端（Queryable）
 *
 * service 即 zenoh key expression；每个请求调用一次 handler，
 * 返回值作为 reply payload。
 ************************************************************************/
class ZenohRpcServerBackend final : public IRpcServerBackend
{
public:
    ZenohRpcServerBackend();
    ~ZenohRpcServerBackend() override;

    bool initialize( ZenohBackend* backend,
                     const std::string& service,
                     std::function<std::string( const std::string& )> handler );

    void shutdown() override;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

/************************************************************************
 * @brief Zenoh RPC 客户端（session get）
 *
 * 与 libmw 语义一致：同步 call 阻塞等待首个 reply，超时返回空串；
 * 异步 call_async 在收到 reply 或查询结束时回调一次。
 ************************************************************************/
class ZenohRpcClientBackend final : public IRpcClientBackend
{
public:
    ZenohRpcClientBackend();
    ~ZenohRpcClientBackend() override;

    bool initialize( ZenohBackend* backend, const std::string& service );

    std::string call( const std::string& request,
                      std::uint64_t timeout_ms = 10000 ) override;
    void call_async(
        const std::string& request,
        std::function<void( const std::string& )> reply_callback,
        std::uint64_t timeout_ms = 10000 ) override;
    void shutdown() override;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

std::unique_ptr<IBackendManager> create_zenoh_backend( const Config& config );

}  // namespace yymw
