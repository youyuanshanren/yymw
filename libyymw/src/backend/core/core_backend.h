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
    /************************************************************************
     * @brief   构造 CoreBackend 对象
     * @param   config
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit CoreBackend( const Config& config );
    /************************************************************************
     * @brief   销毁 CoreBackend 对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ~CoreBackend() override;

    /************************************************************************
     * @brief   构造 CoreBackend 对象
     * @param   CoreBackend
     * **********************************************************************
     * @remarks
     ************************************************************************/
    CoreBackend( const CoreBackend& )            = delete;
    CoreBackend& operator=( const CoreBackend& ) = delete;

    /************************************************************************
     * @brief   initialize
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool initialize() override;
    /************************************************************************
     * @brief   shutdown
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void shutdown() override;

    /************************************************************************
     * @brief   是否 initialized
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool is_initialized() const override;
    /************************************************************************
     * @brief   获取 config
     * @return  const Config&
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] const Config& get_config() const override;

    /************************************************************************
     * @brief   backend name
     * @return  const char*
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] const char* backend_name() const override;
    /************************************************************************
     * @brief   effective shm mode
     * @return  ShmMode
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] ShmMode effective_shm_mode() const override;
    /************************************************************************
     * @brief   shm capability
     * @return  yyshm::ShmCapability
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] yyshm::ShmCapability shm_capability() const override;
    /************************************************************************
     * @brief   shm provider
     * @return  yyshm::Provider*
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] yyshm::Provider* shm_provider() override;

    /************************************************************************
     * @brief   create publisher
     * @param   topic
     * @return  std::unique_ptr<IPublisherBackend>
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::unique_ptr<IPublisherBackend> create_publisher(
        const std::string& topic ) override;
    /************************************************************************
     * @brief   create subscriber
     * @param   topic
     * @param   handler
     * @return  std::unique_ptr<ISubscriberBackend>
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic,
        Subscriber::MessageHandler handler ) override;
    /************************************************************************
     * @brief   create subscriber
     * @param   topic
     * @param   handler
     * @param   connect_endpoint
     * @return  std::unique_ptr<ISubscriberBackend>
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic,
        Subscriber::MessageHandler handler,
        const std::string& connect_endpoint ) override;
    /************************************************************************
     * @brief   create rpc server
     * @param   service
     * @param   handler
     * @return  std::unique_ptr<IRpcServerBackend>
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::unique_ptr<IRpcServerBackend> create_rpc_server(
        const std::string& service,
        std::function<std::string( const std::string& )> handler ) override;
    /************************************************************************
     * @brief   create rpc client
     * @param   service
     * @return  std::unique_ptr<IRpcClientBackend>
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::unique_ptr<IRpcClientBackend> create_rpc_client(
        const std::string& service ) override;

    /************************************************************************
     * @brief   enable discovery
     * @param   metadata
     * @param   on_alive
     * @param   on_dead
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool enable_discovery( const std::string& metadata,
                           PeerAliveHandler on_alive,
                           PeerDeadHandler on_dead ) override;
    /************************************************************************
     * @brief   update discovery metadata
     * @param   metadata
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool update_discovery_metadata( const std::string& metadata ) override;
    /************************************************************************
     * @brief   disable discovery
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void disable_discovery() override;

    /************************************************************************
     * @brief   flush
     * @param   timeout_ms
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool flush( int timeout_ms ) override;
    /************************************************************************
     * @brief   stats
     * @return  NodeStats
     * **********************************************************************
     * @remarks
     ************************************************************************/
    NodeStats stats() const override;
    /************************************************************************
     * @brief   local nodes
     * @return  std::vector<LocalNodeInfo>
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::vector<LocalNodeInfo> local_nodes() const override;

    // ---- 供 pub/sub 后端调用的内部接口（CoreBackend 生命周期由 Middleware
    // 保证
    //      长于其创建的 Publisher/Subscriber）----
    /************************************************************************
     * @brief   route publish
     * @param   topic
     * @param   data
     * @param   size
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool route_publish( const std::string& topic,
                        const void* data,
                        std::size_t size );
    /// 零拷贝发布：同机远端搬运描述符，异机回退拷贝，本机直接投递。DESIGN §7。
    /************************************************************************
     * @brief   route publish shm
     * @param   topic
     * @param   buf
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool route_publish_shm( const std::string& topic, ShmBuffer& buf );
    /// 注销本机发布 topic（Publisher 后端关闭时调用；同步注册表槽主题集合）。
    /************************************************************************
     * @brief   unregister publisher
     * @param   topic
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void unregister_publisher( const std::string& topic );
    /// 登记/注销 RPC 客户端关心的服务名（通告为 sub pattern，跨机 RPC 按 key
    /// 建连）。
    /************************************************************************
     * @brief   register rpc client
     * @param   service
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void register_rpc_client( const std::string& service );
    /************************************************************************
     * @brief   unregister rpc client
     * @param   service
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void unregister_rpc_client( const std::string& service );
    /// 登记本机订阅并把 SUB 通告给已连接对端；返回订阅 id。
    /************************************************************************
     * @brief   register subscriber
     * @param   pattern
     * @param   reliability
     * @param   transports
     * @param   priority
     * @param   deadline_ms
     * @param   handler
     * @return  std::uint64_t
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t register_subscriber(
        const std::string& pattern,
        std::uint8_t reliability,
        std::uint8_t transports,
        std::uint8_t priority,
        std::uint16_t deadline_ms,
        std::function<void( const Message& )> handler );
    /************************************************************************
     * @brief   unregister subscriber
     * @param   id
     * @param   pattern
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void unregister_subscriber( std::uint64_t id, const std::string& pattern );

    // ---- RPC 内部接口（供 rpc 后端调用，DESIGN §8）----
    /************************************************************************
     * @brief   register rpc service
     * @param   service
     * @param   fn
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void register_rpc_service(
        const std::string& service,
        std::function<std::string( const std::string& )> fn );
    /************************************************************************
     * @brief   unregister rpc service
     * @param   service
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void unregister_rpc_service( const std::string& service );
    /************************************************************************
     * @brief   rpc call
     * @param   service
     * @param   request
     * @param   timeout_ms
     * @return  RpcResult
     * **********************************************************************
     * @remarks
     ************************************************************************/
    RpcResult rpc_call( const std::string& service,
                        const std::string& request,
                        std::uint64_t timeout_ms );
    /************************************************************************
     * @brief   rpc call async
     * @param   service
     * @param   request
     * @param   cb
     * @param   timeout_ms
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void rpc_call_async( const std::string& service,
                         const std::string& request,
                         std::function<void( const RpcResult& )> cb,
                         std::uint64_t timeout_ms );

    /// 实际 TCP 监听端口（0=未启用监听）；测试/诊断用。
    /************************************************************************
     * @brief   listen port
     * @return  std::uint16_t
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint16_t listen_port() const;

    /// 是否存在订阅了该精确主题的已连接远端节点（e2e 同步/诊断用）。
    /************************************************************************
     * @brief   是否 remote subscriber
     * @param   topic
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool has_remote_subscriber( const std::string& topic );

    /// 是否已收到某服务的对端通告（RPC e2e 同步/诊断用）。
    /************************************************************************
     * @brief   是否 remote service
     * @param   service
     * @return  true
     * @return  false
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool has_remote_service( const std::string& service );

    /************************************************************************
     * @brief   注册对端上/下线事件回调（LINK_MONITOR §4.4；不依赖发现）
     * @param   cb 事件回调；Down 携带 reason + ErrorCode
     * @return  true 表示注册成功
     * **********************************************************************
     * @remarks
     * 回调在内部线程触发。Up/Down 与 enable_discovery 的 on_alive/on_dead
     * 并存且语义一致；网线拔出秒级收到 "link_down"/TransportLinkDown。
     ************************************************************************/
    bool set_peer_event_callback( PeerEventCallback cb ) override;

    /************************************************************************
     * @brief   最近一次传输层错误码（诊断用）
     * @return  错误码；Ok 表示无未恢复的网络错误
     * **********************************************************************
     * @remarks
     * 每次 peer 掉线（含 link_down / keepalive_timeout / disconnect）时更新。
     ************************************************************************/
    [[nodiscard]] ErrorCode last_transport_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

/************************************************************************
 * @brief   create core backend
 * @param   config
 * @return  std::unique_ptr<IBackendManager>
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::unique_ptr<IBackendManager> create_core_backend( const Config& config );

}  // namespace yymw
