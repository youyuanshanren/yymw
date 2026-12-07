/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 自研后端（core）— 可注入的 IBackendManager 实现（DESIGN §4）。
 * @file    core_backend.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// =============================================================================
// yymw 自研后端（core）— 可注入的 IBackendManager 实现（DESIGN §4）。
//
// 以 yymw 公开层不变为前提，替换 zenoh/nng：CoreBackend 编排
//   NodeContext / TcpTransport / Router / TopicRegistry / DedupWindow /
//   CallbackExecutor，实现 pub/sub 的 TCP 闭环（M1）。UDP/组播/IPC/QoS/分块/
//   ACL 于 M2 接入；SHM 数据面 M3；发现/全局注册表 M4；RPC M5。
//
// 命名一律 yymw（不使用原型工程的标识符）。
// =============================================================================
#include <memory>
#include <string>

#include "yymw/backend.h"

namespace yymw {

class CoreBackend final : public IBackendManager
{
public:
    explicit CoreBackend(const Config& config);
    ~CoreBackend() override;

    CoreBackend(const CoreBackend&) = delete;
    CoreBackend& operator=(const CoreBackend&) = delete;

    bool initialize() override;
    void shutdown() override;

    [[nodiscard]] bool is_initialized() const override;
    [[nodiscard]] const Config& get_config() const override;

    [[nodiscard]] const char* backend_name() const override;
    [[nodiscard]] ShmMode effective_shm_mode() const override;
    [[nodiscard]] yyshm::ShmCapability shm_capability() const override;
    [[nodiscard]] yyshm::Provider* shm_provider() override;

    std::unique_ptr<IPublisherBackend> create_publisher(const std::string& topic) override;
    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic, Subscriber::MessageHandler handler) override;
    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic, Subscriber::MessageHandler handler,
        const std::string& connect_endpoint) override;
    std::unique_ptr<IRpcServerBackend> create_rpc_server(
        const std::string& service, std::function<std::string(const std::string&)> handler) override;
    std::unique_ptr<IRpcClientBackend> create_rpc_client(const std::string& service) override;

    bool enable_discovery(const std::string& metadata, PeerAliveHandler on_alive,
                          PeerDeadHandler on_dead) override;
    bool update_discovery_metadata(const std::string& metadata) override;
    void disable_discovery() override;

    bool flush(int timeout_ms) override;
    NodeStats stats() const override;
    std::vector<LocalNodeInfo> local_nodes() const override;

    // ---- 供 pub/sub 后端调用的内部接口（CoreBackend 生命周期由 Middleware 保证
    //      长于其创建的 Publisher/Subscriber）----
    bool route_publish(const std::string& topic, const void* data, std::size_t size);
    /// 零拷贝发布：同机远端搬运描述符，异机回退拷贝，本机直接投递。DESIGN §7。
    bool route_publish_shm(const std::string& topic, ShmBuffer& buf);
    /// 注销本机发布 topic（Publisher 后端关闭时调用；同步注册表槽主题集合）。
    void unregister_publisher(const std::string& topic);
    /// 登记/注销 RPC 客户端关心的服务名（通告为 sub pattern，跨机 RPC 按 key 建连）。
    void register_rpc_client(const std::string& service);
    void unregister_rpc_client(const std::string& service);
    /// 登记本机订阅并把 SUB 通告给已连接对端；返回订阅 id。
    std::uint64_t register_subscriber(const std::string& pattern, std::uint8_t reliability,
                                      std::uint8_t transports, std::uint8_t priority,
                                      std::uint16_t deadline_ms,
                                      std::function<void(const Message&)> handler);
    void unregister_subscriber(std::uint64_t id, const std::string& pattern);

    // ---- RPC 内部接口（供 rpc 后端调用，DESIGN §8）----
    void register_rpc_service(const std::string& service,
                              std::function<std::string(const std::string&)> fn);
    void unregister_rpc_service(const std::string& service);
    RpcResult rpc_call(const std::string& service, const std::string& request,
                       std::uint64_t timeout_ms);
    void rpc_call_async(const std::string& service, const std::string& request,
                        std::function<void(const RpcResult&)> cb, std::uint64_t timeout_ms);

    /// 实际 TCP 监听端口（0=未启用监听）；测试/诊断用。
    [[nodiscard]] std::uint16_t listen_port() const;

    /// 是否存在订阅了该精确主题的已连接远端节点（e2e 同步/诊断用）。
    [[nodiscard]] bool has_remote_subscriber(const std::string& topic);

    /// 是否已收到某服务的对端通告（RPC e2e 同步/诊断用）。
    [[nodiscard]] bool has_remote_service(const std::string& service);

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

std::unique_ptr<IBackendManager> create_core_backend(const Config& config);

}  // namespace yymw
