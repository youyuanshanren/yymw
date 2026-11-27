#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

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
    ~Middleware();

    Middleware(const Middleware&) = delete;
    Middleware& operator=(const Middleware&) = delete;
    Middleware(Middleware&&) noexcept;
    Middleware& operator=(Middleware&&) noexcept;

    bool initialize(const Config& config);

    /// 从 JSON 配置文件初始化（应用只替换配置文件即可切换后端）
    bool initialize(const std::string& config_file);

    void shutdown();

    [[nodiscard]] bool is_initialized() const;
    [[nodiscard]] const Config& get_config() const;
    [[nodiscard]] BackendType get_backend_type() const;

    /// 实际生效的 SHM 模式（Auto 解析之后）
    [[nodiscard]] ShmMode effective_shm_mode() const;

    /// 本节点 SHM 能力（用于能力通告）
    [[nodiscard]] yyshm::ShmCapability shm_capability() const;

    /// 实际使用的后端名称（"zenohc" / "zenohpico"）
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
    explicit Middleware(BackendType backend);

    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

/************************************************************************
 * @brief 按名称管理 Middleware 实例
 ************************************************************************/
class YYMW_API MiddlewareFactory
{
public:
    static Middleware& get_or_create(const std::string& name,
                                     BackendType backend = BackendType::Zenoh);

    static void shutdown(const std::string& name);
    static void shutdown_all();
    [[nodiscard]] static bool has(const std::string& name);

    MiddlewareFactory() = delete;

private:
    static std::mutex& mutex();
    static std::unordered_map<std::string, std::unique_ptr<Middleware>>& instances();
};

}  // namespace yymw
