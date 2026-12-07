/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   对端节点信息（发现 / 掉线事件载荷）
 * @file    backend.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "yymw/config.h"
#include "yymw/export.h"
#include "yymw/global_registry.h"
#include "yymw/message.h"
#include "yymw/rpc_result.h"
#include "yymw/shm_buffer.h"
#include "yymw/stats.h"
#include "yymw/subscriber.h"
#include "yyshm/protocol.h"

namespace yyshm {
class Provider;
}  // namespace yyshm

namespace yymw {

class IPublisherBackend;
class ISubscriberBackend;
class IRpcServerBackend;
class IRpcClientBackend;

/************************************************************************
 * @brief   对端节点信息（发现 / 掉线事件载荷）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 传输字段由后端填写并据此做投递决策；metadata 为业务不透明元数据
 * （视频格式、能力等），中间件原样搬运、由应用解析。
 ************************************************************************/
struct PeerInfo
{
    std::string node_id;    ///< 对端节点唯一标识
    std::string host_id;    ///< 对端所在的共享内存域 ID
    std::string scope;      ///< "local"（同共享内存域）/ "remote"（跨系统）
    std::string plane;      ///< 投递面决策："shm" / "net"
    std::string transport;  ///< 与对端之间实际使用的传输（tcp / ipc / inproc…）
    std::string endpoint;   ///< 对端通告的数据面端点（发布端 PUB 地址），可为空
    std::string metadata;   ///< 业务不透明元数据
    std::string reason;     ///< 仅 on_dead 有效："disconnect"（连接断开）/
                            ///< "lease_timeout"（租约超时，静默掉线）/ "shutdown"
};

using PeerAliveHandler = std::function<void(const PeerInfo&)>;
using PeerDeadHandler = std::function<void(const PeerInfo&)>;

/************************************************************************
 * @brief   后端管理器接口 — 生命周期与组件工厂
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 默认实现为 zenoh（Middleware 默认构造即使用）；第三方传输层
 * （zmq / nng / 厂商私有协议等）通过继承本接口实现自己的后端，
 * 再注入 Middleware / MiddlewareFactory，适配层完全由外部维护。
 ************************************************************************/
class YYMW_API IBackendManager
{
public:
    virtual ~IBackendManager() = default;

    virtual bool initialize() = 0;
    virtual void shutdown() = 0;

    [[nodiscard]] virtual bool is_initialized() const = 0;
    [[nodiscard]] virtual const Config& get_config() const = 0;

    /// 实际使用的传输层名（如 "zenohc" / "zenohpico" / 自定义名字）
    [[nodiscard]] virtual const char* backend_name() const = 0;

    /// 实际生效的 SHM 模式
    [[nodiscard]] virtual ShmMode effective_shm_mode() const = 0;

    /// 本节点 SHM 能力
    [[nodiscard]] virtual yyshm::ShmCapability shm_capability() const = 0;

    /// External 模式的分配器；Native/Disabled 返回 nullptr
    [[nodiscard]] virtual yyshm::Provider* shm_provider() = 0;

    virtual std::unique_ptr<IPublisherBackend> create_publisher(const std::string& topic) = 0;

    virtual std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic, Subscriber::MessageHandler handler) = 0;

    /// 订阅到指定对端端点（发现得到的 PeerInfo::endpoint）。
    /// connect_endpoint 为空等价于两参版本。默认实现忽略端点、退化为两参版本。
    virtual std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic, Subscriber::MessageHandler handler,
        const std::string& connect_endpoint)
    {
        (void)connect_endpoint;
        return create_subscriber(topic, std::move(handler));
    }

    virtual std::unique_ptr<IRpcServerBackend> create_rpc_server(
        const std::string& service, std::function<std::string(const std::string&)> handler) = 0;

    virtual std::unique_ptr<IRpcClientBackend> create_rpc_client(const std::string& service) = 0;

    // ------------------------------------------------------------------
    // 节点发现 / 掉线检测（可选能力；默认不支持 → 返回 false，后端无需改动）
    // ------------------------------------------------------------------

    /// 开启发现：metadata 为本节点通告的业务元数据；之后对端上线回调
    /// on_alive（含 scope/plane 决策），掉线回调 on_dead（reason 区分
    /// 连接断开与租约超时）。回调在后端内部线程触发，不要在回调里做阻塞操作。
    virtual bool enable_discovery(const std::string& metadata, PeerAliveHandler on_alive,
                                  PeerDeadHandler on_dead)
    {
        (void)metadata; (void)on_alive; (void)on_dead;
        return false;
    }

    /// 更新通告的 metadata（如协商出的视频格式变化）；下一个信标生效
    virtual bool update_discovery_metadata(const std::string& metadata)
    {
        (void)metadata;
        return false;
    }

    virtual void disable_discovery() {}

    // ------------------------------------------------------------------
    // 扩展能力（DESIGN §4.1；默认不支持，自研后端实现）
    // ------------------------------------------------------------------

    /// 排空可靠发送队列；默认 no-op 返回 true。
    virtual bool flush(int timeout_ms)
    {
        (void)timeout_ms;
        return true;
    }

    virtual NodeStats stats() const { return NodeStats{}; }

    virtual std::vector<LocalNodeInfo> local_nodes() const { return {}; }
};

/************************************************************************
 * @brief   发布者后端
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class YYMW_API IPublisherBackend
{
public:
    virtual ~IPublisherBackend() = default;

    virtual bool publish(const void* data, std::size_t size) = 0;
    virtual bool publish(ShmBuffer&& buffer) = 0;
    virtual void shutdown() = 0;

    /// 供 Publisher::borrow() 使用；失败时调用方回退到堆缓冲
    virtual bool allocate_shm(std::size_t size, ShmBuffer& out, std::string* err) = 0;
    [[nodiscard]] virtual std::size_t shm_threshold() const = 0;

    [[nodiscard]] virtual std::uint64_t published_count() const = 0;
    [[nodiscard]] virtual std::uint64_t shm_published_count() const = 0;
    [[nodiscard]] virtual std::uint64_t alloc_failures() const = 0;
};

/************************************************************************
 * @brief   订阅者后端
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class YYMW_API ISubscriberBackend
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
 * @brief   RPC 服务端后端
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class YYMW_API IRpcServerBackend
{
public:
    virtual ~IRpcServerBackend() = default;
    virtual void shutdown() = 0;
};

/************************************************************************
 * @brief   RPC 客户端后端
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class YYMW_API IRpcClientBackend
{
public:
    virtual ~IRpcClientBackend() = default;
    virtual std::string call(const std::string& request, std::uint64_t timeout_ms = 10000) = 0;
    virtual void call_async(const std::string& request,
                            std::function<void(const std::string&)> reply,
                            std::uint64_t timeout_ms = 10000) = 0;
    virtual void shutdown() = 0;

    // ---- 携带错误码的调用（DESIGN §8；默认由旧字符串签名兜底，自研后端覆写）----
    virtual RpcResult call_result(const std::string& request, std::uint64_t timeout_ms = 10000)
    {
        std::string v = call(request, timeout_ms);
        return RpcResult{RpcStatus::Ok, std::move(v), std::string()};
    }
    virtual void call_async_result(const std::string& request,
                                   std::function<void(const RpcResult&)> reply,
                                   std::uint64_t timeout_ms = 10000)
    {
        call_async(
            request,
            [reply](const std::string& s) {
                if (reply) {
                    reply(RpcResult{RpcStatus::Ok, s, std::string()});
                }
            },
            timeout_ms);
    }
};

}  // namespace yymw
