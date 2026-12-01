#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "yymw/backend.h"
#include "yymw/config.h"
#include "yymw/export.h"
#include "yymw/subscriber.h"
#include "yyshm/protocol.h"

namespace yymw {

class Publisher;
class Subscriber;
class RpcServer;
class RpcClient;

/************************************************************************
 * @brief 中间件管理类
 *
 * 与 libmw::Middleware 结构一致，增加 SHM 能力查询与统计。
 ************************************************************************/
class YYMW_API Middleware
{
    friend class MiddlewareFactory;

public:
    /************************************************************************
     * @brief 默认使用 zenoh 传输后端
     ************************************************************************/
    Middleware();

    /************************************************************************
     * @brief 注入自定义传输后端（zmq / nng / 厂商私有协议等）
     *
     * 外部实现 IBackendManager（yymw/backend.h）并自行构造完成
     * （后端在构造函数中消化自己的配置）；所有权由 Middleware 接管，
     * 析构时自动 shutdown 并销毁。传 nullptr 等价于默认 zenoh。
     ************************************************************************/
    explicit Middleware(std::unique_ptr<IBackendManager> custom_backend);

    ~Middleware();

    Middleware(const Middleware&) = delete;
    Middleware& operator=(const Middleware&) = delete;
    Middleware(Middleware&&) noexcept;
    Middleware& operator=(Middleware&&) noexcept;

    bool initialize(const Config& config);

    /// 从 JSON 配置文件初始化（应用只替换配置文件即可调整连接参数）
    bool initialize(const std::string& config_file);

    void shutdown();

    [[nodiscard]] bool is_initialized() const;
    [[nodiscard]] const Config& get_config() const;

    /// 实际生效的 SHM 模式（Auto 解析之后）
    [[nodiscard]] ShmMode effective_shm_mode() const;

    /// 本节点 SHM 能力（用于能力通告）
    [[nodiscard]] yyshm::ShmCapability shm_capability() const;

    /// 实际使用的传输层名称（"zenohc" / "zenohpico"，或注入后端的自定义名字）
    [[nodiscard]] const char* backend_name() const;

    // ------------------------------------------------------------------
    // 工厂方法
    // ------------------------------------------------------------------
    [[nodiscard]] std::unique_ptr<Publisher> create_publisher(const std::string& topic);

    [[nodiscard]] std::unique_ptr<Subscriber> create_subscriber(const std::string& topic,
                                                                Subscriber::MessageHandler handler);

    [[nodiscard]] std::unique_ptr<Subscriber> create_subscriber(const std::string& topic,
                                                                Subscriber::LegacyHandler handler);

    [[nodiscard]] std::unique_ptr<RpcServer> create_rpc_server(
        const std::string& service, std::function<std::string(const std::string&)> handler);

    [[nodiscard]] std::unique_ptr<RpcClient> create_rpc_client(const std::string& service);

    // ------------------------------------------------------------------
    // 节点发现
    // ------------------------------------------------------------------
    bool enable_discovery(std::function<void(const std::string&)> on_alive,
                          std::function<void(const std::string&)> on_dead);

    void disable_discovery();

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

/************************************************************************
 * @brief 按名称管理 Middleware 实例
 ************************************************************************/
class YYMW_API MiddlewareFactory
{
public:
    /// 默认 zenoh 后端
    static Middleware& get_or_create(const std::string& name);

    /// 注入自定义传输后端；name 已存在时返回已有实例，传入的 backend
    /// 不会被使用（调用方可用 has() 先检查）。
    static Middleware& get_or_create(const std::string& name,
                                     std::unique_ptr<IBackendManager> backend);

    static void shutdown(const std::string& name);
    static void shutdown_all();
    [[nodiscard]] static bool has(const std::string& name);

    MiddlewareFactory() = delete;

private:
    static std::mutex& mutex();
    static std::unordered_map<std::string, std::unique_ptr<Middleware>>& instances();
};

}  // namespace yymw
