/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   中间件管理类
 * @file    middleware.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "yymw/backend.h"
#include "yymw/config.h"
#include "yymw/export.h"
#include "yymw/global_registry.h"
#include "yymw/stats.h"
#include "yymw/subscriber.h"
#include "yymw/typed_bus.h"
#include "yymw/typed_publisher.h"
#include "yyshm/protocol.h"

namespace yymw {

class Publisher;
class Subscriber;
class RpcServer;
class RpcClient;

/************************************************************************
 * @brief   中间件管理类
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 增加 SHM 能力查询与统计。
 ************************************************************************/
class YYMW_API Middleware
{
    friend class MiddlewareFactory;

public:
    /************************************************************************
     * @brief   构造中间件实例，默认使用内置传输后端
     * **********************************************************************
     * @remarks
     * 默认使用自研 core 后端
     ************************************************************************/
    Middleware();

    /************************************************************************
     * @brief   构造中间件并接管注入的自定义传输后端
     * @param   custom_backend 外部自行构造且已自带配置的后端实现；传 nullptr
     * 时使用默认后端
     * **********************************************************************
     * @remarks
     * 支持任意外部传输实现，需实现 IBackendManager（yymw/backend.h）
     * 所有权归 Middleware，初始化时接管，析构时自动 shutdown 并销毁
     * 传 nullptr 等价于默认后端
     ************************************************************************/
    explicit Middleware( std::unique_ptr<IBackendManager> custom_backend );

    /************************************************************************
     * @brief   析构中间件，自动关闭后端并释放资源
     * **********************************************************************
     * @remarks
     * 析构中调用 shutdown() 并吞掉可能的异常
     ************************************************************************/
    ~Middleware();

    /************************************************************************
     * @brief   禁用拷贝构造，中间件实例不可拷贝
     * **********************************************************************
     * @remarks
     ************************************************************************/
    Middleware( const Middleware& )            = delete;
    Middleware& operator=( const Middleware& ) = delete;

    /************************************************************************
     * @brief   移动构造中间件，接管原实例的实现对象
     * **********************************************************************
     * @remarks
     * 拷贝构造与拷贝赋值已删除
     ************************************************************************/
    Middleware( Middleware&& ) noexcept;
    Middleware& operator=( Middleware&& ) noexcept;

    /************************************************************************
     * @brief   使用给定配置初始化中间件并创建传输后端
     * @param   config 中间件配置，含连接参数与 SHM 模式等
     * @return  true 表示初始化成功；false 表示后端创建或初始化失败
     * **********************************************************************
     * @remarks
     * 已初始化时重复调用直接返回 true
     * 注入的自定义后端在初始化时被接管，否则创建自研 core 后端
     ************************************************************************/
    bool initialize( const Config& config );

    /************************************************************************
     * @brief   关闭传输后端并将中间件置为未初始化状态
     * **********************************************************************
     * @remarks
     * 操作幂等，可重复调用
     * 后端对象保留到 Middleware 析构时释放，避免组件持有的裸指针悬空
     ************************************************************************/
    void shutdown();

    /************************************************************************
     * @brief   判断中间件是否已成功初始化
     * @return  true 表示已初始化且后端可用；false 表示未初始化或后端不可用
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool isInitialized() const;

    /************************************************************************
     * @brief   返回最近一次 initialize / shutdown 相关错误详情
     * @return  ErrorInfo；initialize 返回 false 时非 Ok，成功或 shutdown 后
     * 为空（Ok）
     * **********************************************************************
     * @remarks
     * 非致命降级原因通过 NodeStats.registry_error / fallback_reason 查看。
     ************************************************************************/
    [[nodiscard]] ErrorInfo lastError() const;

    /************************************************************************
     * @brief   返回当前生效的中间件配置
     * @return  当前配置的常量引用
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] const Config& getConfig() const;

    /************************************************************************
     * @brief   返回 Auto 解析后实际生效的 SHM 模式
     * @return  当前生效的 SHM 模式；后端未创建时返回 Disabled
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] ShmMode effectiveShmMode() const;

    /************************************************************************
     * @brief   返回本节点的 SHM 能力集，用于能力通告
     * @return  本节点 SHM 能力；后端未创建时返回空能力对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] yyshm::ShmCapability shmCapability() const;

    /************************************************************************
     * @brief   返回实际使用的传输层名称
     * @return  传输层名称，如 core 或注入后端的自定义名字；后端未创建时返回
     * none
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] const char* backendName() const;

    // ------------------------------------------------------------------
    // 工厂方法
    // ------------------------------------------------------------------

    /************************************************************************
     * @brief   创建发布指定主题消息的发布器
     * @param   topic 要发布的主题名
     * @param   scope 发布范围（创建时声明、生命周期内不变），默认 All
     * 等价旧行为
     * @return  发布器对象；中间件未初始化或后端创建失败时返回 nullptr
     * **********************************************************************
     * @remarks
     * 按 chunked 配置包装后端发布器，支持分块发送
     * scope 常用具名组合（Qt 风格）：LocalOnly / HostOnly / RemoteOnly /
     * LocalAndHost / All / AllNoShm；也可按位组合基础位
     ************************************************************************/
    [[nodiscard]] std::unique_ptr<Publisher> createPublisher(
        const std::string& topic,
        PubScope scope = PubScope::All );

    /************************************************************************
     * @brief   创建订阅器，使用 MessageHandler 回调接收消息
     * @param   topic 要订阅的主题名
     * @param   handler 处理完整 Message 的消息回调
     * @param   connect_endpoint 可选连接端点，默认空
     * @return  订阅器对象；中间件未初始化或后端创建失败时返回 nullptr
     * **********************************************************************
     * @remarks
     * 后端消息路由到 Subscriber::on_backend_message，分块消息重组后回调业务
     * 普通消息直接透传
     ************************************************************************/
    [[nodiscard]] std::unique_ptr<Subscriber> createSubscriber(
        const std::string& topic,
        Subscriber::MessageHandler handler,
        const std::string& connect_endpoint = {} );

    /************************************************************************
     * @brief   创建订阅器，使用旧式数据指针回调接收消息
     * @param   topic 要订阅的主题名
     * @param   handler 旧版回调，接收载荷地址、长度与发布者 key
     * @param   connect_endpoint 可选连接端点，默认空
     * @return  订阅器对象；中间件未初始化或后端创建失败时返回 nullptr
     * **********************************************************************
     * @remarks
     * LegacyHandler 被适配为 MessageHandler，回调参数为载荷地址、字节数与
     * sender
     ************************************************************************/
    [[nodiscard]] std::unique_ptr<Subscriber> createSubscriber(
        const std::string& topic,
        Subscriber::LegacyHandler handler,
        const std::string& connect_endpoint = {} );

    // ------------------------------------------------------------------
    // 进程内类型化消息总线（进程内类型化总线设计）
    // ------------------------------------------------------------------

    /************************************************************************
     * @brief   获取本 Middleware 的进程内类型化总线（可显式共享）
     * @return  已启用时返回 LocalBus；inproc.enabled=false 时返回 nullptr
     * **********************************************************************
     * @remarks
     * 不依赖网络初始化成功；首次访问时按当前 Config.inproc 懒创建。
     ************************************************************************/
    [[nodiscard]] std::shared_ptr<LocalBus> localBus() const;

    /************************************************************************
     * @brief   创建类型化发布者：本地共享指针发布 + 按需编码走后端
     * @param   topic 主题名
     * @param   scope 发布范围，默认 All（InProc 位控 LocalBus，Host/Remote
     * 位控字节后端）
     * @param   codec 编解码器
     * @remarks
     * scope 缺 InProc 位时不挂 LocalBus（返回 nullptr）；缺 Host/Remote 位
     * 时不接字节后端（等价 createLocalPublisher）
     ************************************************************************/
    template <class T, class Codec = NoCodec<T>>
    [[nodiscard]] std::unique_ptr<TypedPublisher<T, Codec>>
    createTypedPublisher( const std::string& topic,
                          PubScope scope = PubScope::All,
                          Codec codec = {} )
    {
        TypedPublisherContext ctx =
            makeTypedPublisherContext( topic, true, scope );
        if ( !ctx.bus )
        {
            return nullptr;
        }
        return std::unique_ptr<TypedPublisher<T, Codec>>(
            new TypedPublisher<T, Codec>(
                std::move( ctx ), topic, std::move( codec ) ) );
    }

    /************************************************************************
     * @brief   创建仅本地类型化发布者（不触达后端，不要求 codec）
     ************************************************************************/
    template <class T>
    [[nodiscard]] std::unique_ptr<TypedPublisher<T, NoCodec<T>>>
    createLocalPublisher( const std::string& topic )
    {
        TypedPublisherContext ctx = makeTypedPublisherContext( topic, false );
        if ( !ctx.bus )
        {
            return nullptr;
        }
        return std::unique_ptr<TypedPublisher<T, NoCodec<T>>>(
            new TypedPublisher<T, NoCodec<T>>(
                std::move( ctx ), topic, NoCodec<T> {} ) );
    }

    /************************************************************************
     * @brief   类型化订阅，返回 RAII 句柄；默认仅本地源
     ************************************************************************/
    template <class T>
    [[nodiscard]] TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T> )> handler )
    {
        auto bus = localBus();
        if ( !bus )
        {
            return {};
        }
        return bus->subscribe<T>( pattern, std::move( handler ) );
    }

    /************************************************************************
     * @brief   类型化订阅（回调可获取实际发布 topic）
     ************************************************************************/
    template <class T>
    [[nodiscard]] TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T>, const std::string& )>
            handler )
    {
        auto bus = localBus();
        if ( !bus )
        {
            return {};
        }
        return bus->subscribe<T>( pattern, std::move( handler ) );
    }

    /************************************************************************
     * @brief   类型化订阅（指定源与远端解码器）
     * @remarks
     * Local 注册 LocalBus；Remote 注册 remote-only 后端代理并 decode 后
     * 汇入同一订阅 strand；All 为两者叠加。
     ************************************************************************/
    template <class T, class Codec>
    [[nodiscard]] TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T> )> handler,
        SourceMask sources,
        Codec codec );

    /************************************************************************
     * @brief   从帧池取可写对象（发布后由帧池/引用计数管理归还）
     ************************************************************************/
    template <class T, class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args )
    {
        auto bus = localBus();
        if ( !bus )
        {
            return std::make_shared<T>( std::forward<Args>( args )... );
        }
        return bus->acquire<T>( std::forward<Args>( args )... );
    }

    /************************************************************************
     * @brief   就地构造并发布（走默认 LocalBus 帧池）
     ************************************************************************/
    template <class T, class... Args>
    void emplace( const std::string& topic, Args&&... args )
    {
        auto bus = localBus();
        if ( bus )
        {
            bus->emplace<T>( topic, std::forward<Args>( args )... );
        }
    }

    /************************************************************************
     * @brief   创建并返回一个 RPC 服务端
     * @param   service 服务名
     * @param   handler 请求处理函数，输入请求字符串并返回响应字符串
     * @return  RPC 服务端对象；中间件未初始化或后端创建失败时返回 nullptr
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::unique_ptr<RpcServer> createRpcServer(
        const std::string& service,
        std::function<std::string( const std::string& )> handler );

    /************************************************************************
     * @brief   创建并返回一个指定服务的 RPC 客户端
     * @param   service 目标服务名
     * @return  RPC 客户端对象；中间件未初始化或后端创建失败时返回 nullptr
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::unique_ptr<RpcClient> createRpcClient(
        const std::string& service );

    // ------------------------------------------------------------------
    // 节点发现（能力取决于后端）
    // ------------------------------------------------------------------

    /************************************************************************
     * @brief   开启节点发现并注册对端上下线回调
     * @param   metadata 本节点通告的业务元数据（如视频格式），中间件不解析
     * @param   on_alive 对端上线、重连后重新通告或 metadata 变化时触发
     * @param   on_dead 对端掉线时触发，PeerInfo::reason 区分连接断开与租约超时
     * @return  true 表示开启成功；false 表示未初始化或后端不支持发现
     * **********************************************************************
     * @remarks
     * 回调在后端内部线程触发，不要在回调里阻塞或调用 disableDiscovery
     * 发现、握手与掉线判定整体委托给传输后端
     ************************************************************************/
    bool enableDiscovery( const std::string& metadata,
                           PeerAliveHandler on_alive,
                           PeerDeadHandler on_dead );

    /************************************************************************
     * @brief   开启节点发现，回调仅接收对端 node_id
     * @param   on_alive 对端上线或 metadata 变化时触发，参数为对端 node_id
     * @param   on_dead 对端掉线时触发，参数为对端 node_id
     * @return  true 表示开启成功；false 表示未初始化或后端不支持发现
     * **********************************************************************
     * @remarks
     * 兼容签名，metadata 通告为空
     * 回调在后端内部线程触发，不要在回调里阻塞或调用 disableDiscovery
     ************************************************************************/
    bool enableDiscovery( std::function<void( const std::string& )> on_alive,
                           std::function<void( const std::string& )> on_dead );

    /************************************************************************
     * @brief   更新本节点在发现中通告的 metadata
     * @param   metadata 新的业务元数据
     * @return  true 表示更新成功；false 表示未初始化或后端不支持
     * **********************************************************************
     * @remarks
     * 新 metadata 在下一个信标生效
     ************************************************************************/
    bool updateDiscoveryMetadata( const std::string& metadata );

    /************************************************************************
     * @brief   关闭节点发现
     * **********************************************************************
     * @remarks
     * 后端未创建时为空操作
     ************************************************************************/
    void disableDiscovery();

    /************************************************************************
     * @brief   注册对端上/下线事件回调（LINK_MONITOR §4.4；不依赖发现）
     * @param   cb 事件回调；Down 事件携带 reason + ErrorCode：
     *   "link_down"/TransportLinkDown（本机网线/网卡断开）、
     *   "keepalive_timeout"/TransportHeartbeatTimeout（对端心跳超时）、
     *   "disconnect"/TransportDisconnected（连接断开）、"bye"（优雅退出）
     * @return  true 表示注册成功；false 表示未初始化或后端不支持
     * **********************************************************************
     * @remarks
     * 与 enableDiscovery 的 on_alive/on_dead 并存、语义一致（后端会同时
     * 触发两路回调）。回调在后端内部线程触发，不要在此做阻塞操作。
     ************************************************************************/
    bool setPeerEventCallback( PeerEventCallback cb );

    // ------------------------------------------------------------------
    // 扩展能力（DESIGN §4.1）：排空可靠发送队列、指标、本机节点枚举
    // ------------------------------------------------------------------

    /************************************************************************
     * @brief   排空所有可靠发送队列，等待最长指定毫秒数
     * @param   timeout_ms 排空超时时间（毫秒），默认 1000
     * @return  true 表示队列排空成功；false 表示超时、失败或后端未创建
     * **********************************************************************
     * @remarks
     * shutdown() 不调用 flush，需要排空时显式调用本方法
     ************************************************************************/
    bool flush( int timeout_ms = 1000 );

    /************************************************************************
     * @brief   返回节点指标快照，供诊断使用
     * @return  当前节点指标快照；后端未创建时返回空 NodeStats
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] NodeStats stats() const;

    /************************************************************************
     * @brief   返回本机全局注册表中存活节点列表
     * @return  存活节点信息列表；后端未创建时返回空列表
     * **********************************************************************
     * @remarks
     * 只读遍历，参见 DESIGN §9.2
     ************************************************************************/
    [[nodiscard]] std::vector<LocalNodeInfo> localNodes() const;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;

    TypedPublisherContext makeTypedPublisherContext(
        const std::string& topic,
        bool allow_byte,
        PubScope scope = PubScope::All );
    std::shared_ptr<void> startRemoteTypedBridge(
        const std::string& pattern,
        std::function<void( const Message& )> on_message );
};

template <class T, class Codec>
TypedSubscription<T> Middleware::subscribe(
    const std::string& pattern,
    std::function<void( std::shared_ptr<const T> )> handler,
    SourceMask sources,
    Codec codec )
{
    if ( !bus_detail::isValidSubPattern( pattern ) )
    {
        return {};
    }
    auto bus = localBus();
    if ( !bus )
    {
        return {};
    }
    const bool want_local  = hasSource( sources, SourceMask::Local );
    const bool want_remote = hasSource( sources, SourceMask::Remote );

    TypedSubscription<T> sub;
    if ( want_local )
    {
        sub = bus->subscribe<T>( pattern, handler );
    }
    else
    {
        sub = bus->createSink<T>( handler );
    }
    if ( !sub )
    {
        return {};
    }
    if ( !want_remote )
    {
        return sub;
    }

    auto impl       = sub.impl_;
    auto weak_state = sub.state_;
    auto bridge     = startRemoteTypedBridge(
        pattern,
        [ impl, weak_state, bus, pattern, codec = std::move( codec ) ](
            const Message& m ) mutable
        {
            T out {};
            bool ok = false;
            if constexpr ( typed_detail::has_decode<Codec, T>::value )
            {
                ok = static_cast<bool>( codec.decode( m, out ) );
            }
            if ( !ok )
            {
                bus->noteDecodeFailure();
                return;
            }
            auto ptr = std::shared_ptr<const T>(
                std::make_shared<T>( std::move( out ) ) );
            bus_detail::feedExternal(
                weak_state,
                impl,
                m.topic().empty() ? pattern : m.topic(),
                std::type_index( typeid( T ) ),
                std::shared_ptr<const void>( ptr ) );
        } );
    if ( !bridge )
    {
        // 网络未初始化时仅保留本地源；Remote-only 或已初始化但注册失败则失效
        if ( !want_local || isInitialized() )
        {
            sub.reset();
            return {};
        }
        return sub;
    }
    sub.auxiliary_ = std::move( bridge );
    return sub;
}

/************************************************************************
 * @brief   按名称管理 Middleware 实例
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class YYMW_API MiddlewareFactory
{
public:
    /************************************************************************
     * @brief   按名称获取中间件实例，不存在时以默认后端创建
     * @param   name 中间件实例名称
     * @return  对应名称的中间件实例引用
     * **********************************************************************
     * @remarks
     * 实例已存在时直接返回，不创建新实例
     * 新实例使用默认的自研 core 后端
     ************************************************************************/
    static Middleware& getOrCreate( const std::string& name );

    /************************************************************************
     * @brief   按名称获取或创建注入自定义后端的中间件实例
     * @param   name 中间件实例名称
     * @param   backend 要注入的自定义传输后端；名称已存在时该后端不会被使用
     * @return  对应名称的中间件实例引用
     * **********************************************************************
     * @remarks
     * name 已存在时直接返回已有实例并忽略传入的 backend
     * 调用方可用 has() 先检查实例是否存在
     ************************************************************************/
    static Middleware& getOrCreate(
        const std::string& name,
        std::unique_ptr<IBackendManager> backend );

    /************************************************************************
     * @brief   关闭并移除指定名称的中间件实例
     * @param   name 中间件实例名称
     * **********************************************************************
     * @remarks
     * 名称不存在时为空操作
     ************************************************************************/
    static void shutdown( const std::string& name );

    /************************************************************************
     * @brief   关闭并移除所有已命名的中间件实例
     * **********************************************************************
     * @remarks
     ************************************************************************/
    static void shutdownAll();

    /************************************************************************
     * @brief   判断指定名称的中间件实例是否存在
     * @param   name 中间件实例名称
     * @return  true 表示实例存在；false 表示不存在
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] static bool has( const std::string& name );

    /************************************************************************
     * @brief   删除默认构造函数，工厂类不可实例化
     * **********************************************************************
     * @remarks
     ************************************************************************/
    MiddlewareFactory() = delete;

private:
    /************************************************************************
     * @brief   返回保护实例注册表的静态互斥锁
     * @return  工厂内部使用的静态互斥锁引用
     * **********************************************************************
     * @remarks
     ************************************************************************/
    static std::mutex& mutex();

    /************************************************************************
     * @brief   返回按名称索引的中间件实例注册表
     * @return  实例注册表的静态引用
     * **********************************************************************
     * @remarks
     ************************************************************************/
    static std::unordered_map<std::string, std::unique_ptr<Middleware>>&
    instances();
};

}  // namespace yymw
