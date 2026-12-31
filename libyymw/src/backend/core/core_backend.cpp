/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   "tcp/1.2.3.4:7447" → "1.2.3.4:7447"；裸 "ip:port" 原样返回
 * @file    core_backend.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "core_backend.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "acl_engine.h"
#include "callback_executor.h"
#include "common.h"
#include "dedup_window.h"
#include "discovery_manager.h"
#include "frame_codec.h"
#include "history_store.h"
#include "loopback_directory.h"
#include "node_context.h"
#include "qos_scheduler.h"
#include "router.h"
#include "rpc_dispatcher.h"
#include "shm_global_registry.h"
#include "shm_plane.h"
#include "topic_matcher.h"
#include "topic_registry.h"

#include "../../pal/pal_socket.h"
#include "../../pal/pal_time.h"
#include "transport/datagram_transport.h"
#include "transport/ipc_transport.h"
#include "transport/tcp_transport.h"
#include "yymw/network_information.h"
#include "yymw/rpc_result.h"
#include "yymw/shm_buffer.h"
#include "yymw/subscriber.h"
#include "yyshm/pool.h"

namespace yymw {
namespace {

using core::Frame;
using core::SubInfo;

std::string stripScheme( const std::string& ep )
{
    // "tcp/1.2.3.4:7447" → "1.2.3.4:7447"；裸 "ip:port" 原样返回
    auto p = ep.find( '/' );
    return p == std::string::npos ? ep : ep.substr( p + 1 );
}

bool parseHostPort( const std::string& s,
                      std::string* host,
                      std::uint16_t* port )
{
    auto c = s.rfind( ':' );
    if ( c == std::string::npos || c + 1 >= s.size() )
    {
        return false;
    }
    *host   = s.substr( 0, c );
    long pv = std::strtol( s.c_str() + c + 1, nullptr, 10 );
    *port   = static_cast<std::uint16_t>( pv );
    // host 合法性：不允许含 '/'。典型误写 "tcp://host:port" 经 stripScheme
    // （截取首个 '/' 之后的内容）会残留 "/host"，此前只判空不判字符，导致监听/
    // 拨号静默失败；此处按非法端点处理并打印 warning（level 0，默认可见）。
    if ( host->empty() || host->find( '/' ) != std::string::npos )
    {
        YYMW_CORE_LOG( 0,
                       "core backend: invalid endpoint \"%s\" (expect \"host:port\" or "
                       "\"tcp/host:port\"; \"tcp://host:port\" is not supported)",
                       s.c_str() );
        return false;
    }
    // 允许 port==0（监听时由内核分配临时端口）；连接侧另行校验 port>0
    return pv >= 0 && pv <= 65535;
}

}  // namespace

// router 内建服务线格式辅助（小端；str16 = u16 长度 + 字节）。
namespace router_wire {

inline void putU8( std::string& s, std::uint8_t v )
{
    s.push_back( static_cast<char>( v ) );
}

inline void putStr16( std::string& s, const std::string& v )
{
    core::putU16le( s, static_cast<std::uint16_t>( v.size() ) );
    s.append( v );
}

}  // namespace router_wire

// =============================================================================
// CoreBackend::Impl — 组件编排与帧分发
// =============================================================================
struct CoreBackend::Impl
{
    struct PeerRuntime
    {
        std::string node_id;
        std::string host_id;
        std::string system_id;  // HELLO 尾字段；旧对端缺省同 host_id（DESIGN §18）
        std::uint32_t caps = 0;
        std::string endpoint;
    };

    explicit Impl( const Config& cfg )
        : config( cfg )
    {
    }

    // 防御性收尾：未经 shutdown() 直接析构时，停掉 leave 扫描线程，避免
    // std::thread 仍 joinable 触发 terminate。
    ~Impl()
    {
        leave_stop_.store( true );
        if ( leave_th_.joinable() )
        {
            leave_th_.join();
        }
    }

    Config config;
    core::NodeContext ctx;
    core::CallbackExecutor exec;
    core::TopicRegistry reg;
    core::DedupWindow dedup;
    core::AclEngine
        acl;  // 白/黑名单运行时判定（DESIGN §12；initialize 时 configure）
    std::unique_ptr<core::TcpTransport> tcp;
    std::unique_ptr<core::DatagramTransport>
        udp;  // BestEffort 数据报通道（M2；enable_udp 时创建）
    std::unique_ptr<core::IpcTransport>
        ipc;  // 同机 UDS 数据通道（net.ipc_mode=uds 时创建）
    std::unique_ptr<core::QosScheduler> qos;  // 生效 QoS 解析（通道选择依据）
    std::unique_ptr<core::ShmPlane> shm;      // 同机零拷贝数据面（M3）
    std::unique_ptr<core::Router> router;
    std::unique_ptr<core::DiscoveryManager> discovery;  // beacon/租约发现（M4）
    std::unique_ptr<core::ShmGlobalRegistry> registry;  // 本机全局注册表（M4）
    std::unique_ptr<core::LoopbackDirectory> ldb;       // fallback 引导目录
    bool fallback_active = false;  // registry.enabled && policy=="fallback"
    // 注册表/fallback 错误与生命周期状态
    mutable std::mutex error_m_;
    ErrorInfo last_error_;
    std::string registry_last_path_;
    std::string registry_last_error_;
    ErrorInfo registry_failure_;
    // 保护 registry unique_ptr 的发布/替换/reset 与业务线程解引用之间的
    // UAF 窗口（autoconn 守护线程会退避重试并重建 registry）。锁内只做
    // 判空/快照拷贝，禁止持锁拨号或 join，避免非递归锁重入死锁。
    mutable std::mutex registry_m_;
    std::uint32_t registry_retry_delay_ms_ = 0;  // 当前退避间隔（0=尚未计）
    std::uint64_t registry_next_retry_ms_  = 0;  // 下次允许重试的单调时刻
    std::uint64_t registry_reopens_        = 0;  // 重试打开成功次数
    // 链路监控（DESIGN LINK_MONITOR §4.2/§4.5）：拔线秒级上报 link_down、
    // 插回重触发启动握手（注册表扫描 + beacon 通告）自动恢复。
    std::unique_ptr<NetworkInformation> netmon;
    std::atomic<bool> link_down_ { false };
    std::atomic<std::uint32_t> last_transport_error_ {
        static_cast<std::uint32_t>( ErrorCode::Ok )
    };
    // 对端上/下线事件回调（不依赖 enableDiscovery；§4.4）
    std::mutex pev_m;
    PeerEventCallback on_peer_event;
    // 零配置同机 topic 自动建连（DESIGN_OPT §3.0）：周期扫描注册表存活节点，
    // pub/sub 主题匹配且未连接 → 直连
    // 127.0.0.1:ctrl_port；节点重启后经新槽自动重建。
    std::thread autoconn_th_;
    std::atomic<bool> autoconn_stop_ { false };
    // MSG_BYE 优雅退出跟踪（on_peer_down 的 reason 标注，§3.0.1 要点 6）
    std::mutex bye_m;
    std::unordered_set<std::string> bye_nodes_;
    // 匹配回发去重：uuid_hex → 已回发的 topics_version（§3.0.1 要点 5）
    std::mutex ann_m;
    std::unordered_map<std::string, std::uint32_t> ann_seen_;
    // RPC 客户端关心的服务名（通告为 sub pattern，支撑跨机 RPC 按 key 建连）
    std::unordered_set<std::string> rpc_client_svcs_;
    std::unique_ptr<core::RpcDispatcher> rpc_disp;  // RPC 客户端在途派发（M5）
    std::shared_ptr<core::Lane> rpc_lane;  // 服务端 handler 串行 lane（M5）
    std::atomic<bool> initialized { false };
    // 部分初始化回滚生命周期：started_ 置位早于任何资源创建，teardown_done_
    // 保证 shutdown 幂等且能回收中途失败（如 strict 注册表打开失败）的资源。
    std::atomic<bool> started_ { false };
    std::atomic<bool> teardown_done_ { false };

    // ---- router 固定 relay / 历史回看（DESIGN §18；非 router 节点全部闲置）----
    bool is_router = false;  // node_role.router && router.enabled
    bool relay_active
        = false;             // is_router && relay.enabled（数据面桥接/扇出开关）
    // discovery.scope="local"（DESIGN §9.5）：不启动网络 beacon，同机建连走
    // 注册表，跨设备数据只经 router 链（router.peers 静态互联）。
    bool discovery_scope_local = false;
    std::unique_ptr<core::HistoryStore> history;
    std::vector<core::TopicMatcher>
        hist_matchers_;  // history.patterns 预编译（init 后不变）
    // 本系统可见 router 节点（beacon caps 带 kCapRouter 且 system_id 匹配）；
    // 非空时业务节点不再向远端系统 publisher 下发 SUB（单入口收敛，挂掉后
    // 回退直连重放，DESIGN §18.2）
    std::mutex rt_m;
    std::unordered_set<std::string> router_nodes_;
    std::atomic<std::uint64_t> relay_fanout_sent_ { 0 };
    std::atomic<std::uint64_t> relay_fanout_dropped_ { 0 };
    std::atomic<std::uint64_t> relay_shm_alloc_fail_ { 0 };
    std::atomic<std::uint64_t> relay_direct_fallback_ { 0 };

    [[nodiscard]] bool routerVisible()
    {
        std::lock_guard<std::mutex> lk( rt_m );
        return !router_nodes_.empty();
    }

    // ---- RPC（M5，DESIGN §8）----
    mutable std::mutex rpc_m;
    std::unordered_map<std::string,
                       std::function<std::string( const std::string& )>>
        rpc_services;  // 本节点提供的服务：service → handler
    std::unordered_map<std::string, std::vector<std::string>>
        rpc_remote_svcs;  // 对端服务：service → 提供节点 id 列表

    mutable std::mutex peers_m;
    std::unordered_map<std::string, PeerRuntime> peers;

    // 发现（M4 完整实现；M1 仅保存回调，on_peer_up/down 触发）
    std::atomic<bool> discovery_enabled { false };
    std::mutex disc_m;
    std::string discovery_metadata;
    std::unordered_map<std::string, std::string>
        disc_meta;  // uuid_hex → beacon metadata（M4）
    PeerAliveHandler on_alive;
    PeerDeadHandler on_dead;

    // leave 被抑制（TCP 仍连接）时的待判死项：node → 判死截止时间（ms）。
    // DiscoveryManager 收到 leave beacon 即把节点移出租约表，不会再产生
    // lease_timeout；若此处不补齐，“对端停发现但 TCP 仍连”将永久无事件。
    std::mutex leave_m;
    std::unordered_map<std::string, std::uint64_t> pending_leave_;
    std::thread leave_th_;
    std::atomic<bool> leave_stop_ { false };
    bool leave_started_ { false };

    // 收到对端 beacon：节点仍在发现域内 → 取消待判死（重新参与发现）。
    void noteBeacon( const std::string& node )
    {
        std::lock_guard<std::mutex> lk( leave_m );
        pending_leave_.erase( node );
    }

    // 记录 leave 待判死：租约到期仍无新 beacon → 按 lease_timeout 判死
    // （与“对端静默停 beacon”语义一致，DESIGN §9.1）。
    void deferLeave( const std::string& node )
    {
        const std::uint64_t lease =
            config.discovery.lease_ms == 0 ? 1000 : config.discovery.lease_ms;
        std::lock_guard<std::mutex> lk( leave_m );
        pending_leave_[ node ] = pal::nowMs() + lease;
        if ( !leave_started_ )
        {
            leave_started_ = true;
            leave_stop_.store( false );
            leave_th_      = std::thread( &Impl::leaveSweepLoop, this );
        }
    }

    void leaveSweepLoop()
    {
        while ( !leave_stop_.load() )
        {
            std::vector<std::string> due;
            {
                std::lock_guard<std::mutex> lk( leave_m );
                const std::uint64_t now = pal::nowMs();
                for ( auto it = pending_leave_.begin();
                      it != pending_leave_.end(); )
                {
                    if ( now >= it->second )
                    {
                        due.push_back( it->first );
                        it = pending_leave_.erase( it );
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            for ( auto& node : due )
            {
                // 期间对端重新参与发现 → noteBeacon 已取消；TCP 已断开 →
                // onPeerDown 已结算（peers 中无该节点时内部早退，不重复上报）。
                onPeerDown( node,
                            "lease_timeout",
                            ErrorCode::DiscoveryLeaseExpired );
            }
            pal::sleepMs( 50 );
        }
    }

    // ---- 帧分发 ----
    void onFrame( const std::string& node_id,
                   Frame& f,
                   const char* transport_tag = "tcp" )
    {
        switch ( f.type )
        {
            case core::MSG_SUB :
            {
                SubInfo s;
                if ( core::decodeSub( f.payload, s ) )
                {
                    // 订阅层 ACL（DESIGN §12 生效点 3）：SUB pattern 命中
                    // deny/allow 规则 → 拒绝登记。
                    if ( !acl.allowTopic( s.pattern ) )
                    {
                        YYMW_CORE_LOG( 1,
                                       "acl: remote sub '%s' from %s denied",
                                       s.pattern.c_str(),
                                       node_id.c_str() );
                        break;
                    }
                    reg.addRemote( node_id, s );
                    // router 聚合订阅（DESIGN §18.3）：下游 subscriber 的 SUB
                    // 向上游转发 + 同步 beacon 通告；只发差集（聚合集已含该
                    // pattern 时不重发）。scope=local 链式形态（§18.7）同时
                    // 通知本系统匹配的 publisher（数据经 router 链导出）。
                    if ( relay_active && reg.patternRemoteCount( s.pattern ) == 1 )
                    {
                        propagateSubUpstream( s, node_id );
                        syncRegistryTopics();
                    }
                }
                break;
            }
            case core::MSG_UNSUB :
            {
                std::string pattern;
                if ( core::decodeUnsub( f.payload, pattern ) )
                {
                    reg.removeRemote( node_id, pattern );
                    // 差集语义（DESIGN §18.3）：仅当聚合集不再含该 pattern
                    // （本系统对该 pattern 兴趣清零）才向上游撤回，避免多
                    // 订阅者部分退订时误撤。
                    if ( relay_active
                         && reg.patternRemoteCount( pattern ) == 0 )
                    {
                        propagateUnsubUpstream( pattern, node_id );
                        syncRegistryTopics();
                    }
                }
                break;
            }
            case core::MSG_DATA :
                if ( router )
                {
                    router->onData( node_id, f, transport_tag );
                }
                break;
            case core::MSG_SHM_DATA :
                onShmFrame( node_id, f );
                break;
            case core::MSG_RPC_REQ :
                handleRpcReq( node_id, f );
                break;
            case core::MSG_RPC_REP :
                handleRpcRep( f );
                break;
            case core::MSG_SVC_ADVERTISE :
                handleSvcAdvertise( node_id, f.topic );
                break;
            case core::MSG_BYE :
                // 对端正常退出（§3.0.1 要点 6）：标记后优雅关闭，on_peer_down
                // 以 reason="bye" 上报、不计异常掉线。
                {
                    std::lock_guard<std::mutex> lk( bye_m );
                    bye_nodes_.insert( node_id );
                }
                if ( tcp )
                {
                    tcp->gracefulClose( node_id );
                }
                break;
            default :
                break;  // PING/PONG 等于后续里程碑接入
        }
    }

    // 收到同机零拷贝描述符帧：解析 src + 描述符，attach 后去重投递（引用随
    // Message 生命周期）。
    void onShmFrame( const std::string& from_node, Frame& f )
    {
        if ( !shm )
        {
            return;
        }
        std::string src;
        std::string desc_bytes;
        if ( !core::splitShmPayload( f.payload, src, desc_bytes ) )
        {
            return;
        }
        yyshm::Descriptor desc {};
        if ( !core::ShmPlane::deserializeDesc( desc_bytes, desc ) )
        {
            shm->noteAttachFail();
            return;
        }
        if ( src.empty() )
        {
            src = from_node;
        }
        auto seg = shm->attach( desc );
        if ( !seg )
        {
            return;  // attach_failures 已计
        }
        shm->noteReceived();
        router->deliverShm( src, std::move( seg ), f.topic, f.seq );
    }

    [[nodiscard]] bool peerIsLocal( const std::string& node_id )
    {
        std::lock_guard<std::mutex> lk( peers_m );
        auto it = peers.find( node_id );
        return it != peers.end() && it->second.host_id == ctx.host_id;
    }

    // 同机对端且双方均通告 UDS 能力 → 该对端的数据帧优先走 UDS 通道（DESIGN
    // §6.2）。
    [[nodiscard]] bool ipcReadyFor( const std::string& node_id )
    {
        if ( !ipc )
        {
            return false;
        }
        std::lock_guard<std::mutex> lk( peers_m );
        auto it = peers.find( node_id );
        return it != peers.end() && it->second.host_id == ctx.host_id
               && ( it->second.caps & core::kCapIpc ) != 0;
    }

    // ---- 零配置同机 topic 自动建连（DESIGN_OPT §3.0 / §9.2 加速视图）----

    // 汇总本机通告主题：消息 pub/sub + RPC 服务（server→pub、client→sub），
    // 同步到注册表槽（同机匹配数据源）与 beacon 通告（跨机匹配数据源），
    // 并触发 beacon 即时补发。pub/sub 创建销毁、RPC 服务登记注销时调用。
    // pub 按 scope 拆分：注册表槽只含 Host 位通告（RemoteOnly 不参与同机
    // 自动建连），beacon 只含 Remote 位通告（LocalOnly/LocalAndHost 不跨机
    // 可见）。
    void syncRegistryTopics()
    {
        std::vector<std::string> host_pubs = reg.hostLocalPubs();
        std::vector<std::string> remote_pubs = reg.remoteLocalPubs();
        std::vector<std::string> subs;
        {
            auto local = reg.allLocal();
            std::unordered_set<std::string> uniq;
            for ( auto& s : local )
            {
                if ( s && uniq.insert( s->pattern ).second )
                {
                    subs.push_back( s->pattern );
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            for ( auto& kv : rpc_services )
            {
                host_pubs.push_back( kv.first );  // RPC server 提供的服务名
                remote_pubs.push_back( kv.first );
            }
            for ( auto& s : rpc_client_svcs_ )
            {
                subs.push_back( s );  // RPC client 关心的服务名
            }
        }
        // router 聚合订阅集纳入 beacon 通告（上游 publisher 可据此反向拨号，
        // DESIGN §18.3）
        if ( relay_active )
        {
            for ( auto& pat : reg.allRemotePatterns() )
            {
                subs.push_back( pat );
            }
        }
        {
            // registry_m_ 收口：与 autoconn 守护线程的重试发布/替换互斥。
            // updateTopics 在锁内完成（仅写共享内存，不拨号、不 join）。
            std::lock_guard<std::mutex> lk( registry_m_ );
            if ( registry && registry->active() )
            {
                registry->updateTopics( host_pubs, subs );
            }
        }
        if ( ldb )
        {
            ldb->updateTopics( host_pubs, subs );
        }
        if ( discovery )
        {
            core::BeaconTopics t;
            t.pubs = std::move( remote_pubs );
            t.subs = std::move( subs );
            discovery->setSelfTopics( std::move( t ) );
        }
    }

    // 收集本机自动建连候选快照：registry 存活节点 ∪ fallback 目录成员，
    // 按 node_id 去重（同一 node_id 以 registry 为基础，目录补齐缺字段/心跳）。
    std::vector<LocalNodeInfo> collectLocalScanNodes()
    {
        std::vector<LocalNodeInfo> nodes;
        {
            std::lock_guard<std::mutex> lk( registry_m_ );
            if ( registry && registry->active() )
            {
                nodes = registry->listAlive();
            }
        }
        if ( ldb && ldb->ready() )
        {
            auto dir_nodes = ldb->snapshot();
            std::unordered_map<std::string, std::size_t> index;
            for ( std::size_t i = 0; i < nodes.size(); ++i )
            {
                index[ nodes[ i ].node_id ] = i;
            }
            for ( auto& dn : dir_nodes )
            {
                if ( dn.node_id.empty() || dn.node_id == ctx.uuid_hex )
                {
                    continue;
                }
                auto it = index.find( dn.node_id );
                if ( it == index.end() )
                {
                    index[ dn.node_id ] = nodes.size();
                    nodes.push_back( std::move( dn ) );
                }
                else
                {
                    auto& dst = nodes[ it->second ];
                    if ( dn.last_heartbeat_ms > dst.last_heartbeat_ms )
                    {
                        dst.last_heartbeat_ms = dn.last_heartbeat_ms;
                    }
                    if ( dst.name.empty() )
                    {
                        dst.name = dn.name;
                    }
                    if ( dst.host_id.empty() )
                    {
                        dst.host_id = dn.host_id;
                    }
                    if ( dst.ctrl_port == 0 )
                    {
                        dst.ctrl_port = dn.ctrl_port;
                    }
                    if ( dst.caps == 0 )
                    {
                        dst.caps = dn.caps;
                    }
                    dst.has_shm = dst.has_shm || dn.has_shm;
                    if ( dst.publish_topics.empty() )
                    {
                        dst.publish_topics = dn.publish_topics;
                    }
                    if ( dst.subscribe_topics.empty() )
                    {
                        dst.subscribe_topics = dn.subscribe_topics;
                    }
                }
            }
        }
        return nodes;
    }

    // 单轮扫描：候选节点 × 本地 pub/sub 兴趣匹配 → 自动直连。
    // 发起方裁决：uuid 字典序小者优先，防双方同时互拨（重复连接由 HELLO
    // 去重兜底）。
    void autoconnectScan()
    {
        auto nodes = collectLocalScanNodes();
        autoconnectScanNodes( nodes );
    }

    void autoconnectScanNodes( const std::vector<LocalNodeInfo>& nodes )
    {
        if ( nodes.empty() )
        {
            return;
        }
        auto subs  = reg.allLocal();
        // 同机自动建连的兴趣判定只用携带 Host 位的发布：RemoteOnly 发布
        // 不参与同机建连匹配（PubScope 契约）。
        auto pubs  = reg.hostLocalPubs();
        // RPC 服务/客户端也算兴趣话题（零配置同机自动建连）
        std::vector<std::string> rpc_pubs, rpc_subs;
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            for ( auto& kv : rpc_services )
                rpc_pubs.push_back( kv.first );
            for ( auto& s : rpc_client_svcs_ )
                rpc_subs.push_back( s );
        }
        bool has_rpc = !rpc_pubs.empty() || !rpc_subs.empty();
        if ( nodes.empty() || ( subs.empty() && pubs.empty() && !has_rpc ) )
        {
            return;
        }
        for ( auto& n : nodes )
        {
            if ( n.host_id != ctx.host_id || n.node_id == ctx.uuid_hex )
            {
                continue;
            }
            // 连接层 ACL：deny 节点不自动建连
            if ( !acl.allowPeer( n.name, "127.0.0.1" ) )
            {
                continue;
            }
            // router 直连（DESIGN §18.2/§9.5）：同机 router 恒为"消费侧"，
            // 有本地订阅即无条件拨号（不受发起方裁决约束；scope=local 下
            // 这是业务节点找到 router 的唯一通道）。可见性/系统归属在
            // HELLO 握手（onPeerUp）按 caps+system_id 复核。
            const bool n_router = ( n.caps & core::kCapRouter ) != 0;
            // 兴趣匹配：我的 sub pattern × 对端 pub topic；我的 pub topic ×
            // 对端 sub pattern；RPC 服务名精确匹配
            bool interest = n_router && !is_router && !subs.empty();
            for ( auto& s : subs )
            {
                for ( auto& t : n.publish_topics )
                {
                    if ( s->matcher.match( t ) )
                    {
                        interest = true;
                        break;
                    }
                }
                if ( interest )
                {
                    break;
                }
            }
            if ( !interest )
            {
                for ( auto& p : pubs )
                {
                    for ( auto& sp : n.subscribe_topics )
                    {
                        if ( core::TopicMatcher::matches( sp, p ) )
                        {
                            interest = true;
                            break;
                        }
                    }
                    if ( interest )
                    {
                        break;
                    }
                }
            }
            // RPC 服务名精确匹配：我的 RPC 服务 × 对端 RPC client sub；我的 RPC client sub × 对端 RPC 服务
            if ( !interest )
            {
                for ( auto& rp : rpc_pubs )
                {
                    for ( auto& ns : n.subscribe_topics )
                    {
                        if ( ns == rp )
                        {
                            interest = true;
                            break;
                        }
                    }
                    if ( interest ) break;
                }
            }
            if ( !interest )
            {
                for ( auto& rs : rpc_subs )
                {
                    for ( auto& np : n.publish_topics )
                    {
                        if ( np == rs )
                        {
                            interest = true;
                            break;
                        }
                    }
                    if ( interest ) break;
                }
            }
            if ( !interest )
            {
                continue;
            }
            {
                std::lock_guard<std::mutex> lk( peers_m );
                if ( peers.count( n.node_id ) != 0 )
                {
                    continue;  // 已连接
                }
            }
            // 发起方裁决（恰一方拨号，DESIGN_OPT §3.0.1）：uuid
            // 小者优先拨对端； 对端无监听端口时由大 uuid
            // 一方兜底拨（否则双方互相等待永无法建连）。
            // router 对端不受裁决约束（§18.2，与 beacon 路径一致）。
            bool i_should_dial = false;
            if ( n_router )
            {
                i_should_dial = n.ctrl_port != 0;
            }
            else if ( ctx.uuid_hex < n.node_id )
            {
                i_should_dial = ( n.ctrl_port != 0 );
            }
            else
            {
                i_should_dial = ( ctx.tcp_port == 0 && n.ctrl_port != 0 );
            }
            if ( i_should_dial && tcp )
            {
                tcp->connect( "127.0.0.1", n.ctrl_port );
            }
        }
    }

    // beacon v2 通告匹配（跨机，DESIGN_OPT §3.0.1）：本地 sub × 对端 pub、
    // 本地 pub × 对端 sub（含 RPC 服务名）。命中且未连接 → 按发起方裁决建连；
    // 对首见 (uuid, topics_version) 的匹配通告单播回发自身通告（快路径）。
    void onDiscoveryAnnounce( const core::DiscoveredNode& n )
    {
        if ( !acl.allowPeer( n.name, n.ctrl_ip ) )
        {
            return;
        }
        // router 可见性登记（DESIGN §18.2）：同系统 + kCapRouter → 记入可见集；
        // 业务节点有本机订阅时无条件连上 router（聚合入口下发 SUB，不必等
        // topic 匹配；空主题 router 也需可连）。先于空主题判定登记。
        const bool n_router = ( n.caps & core::kCapRouter ) != 0
                              && n.system_id == ctx.system_id && !is_router;
        bool router_first = false;
        if ( n_router )
        {
            std::lock_guard<std::mutex> lk( rt_m );
            auto ins = router_nodes_.insert( n.uuid_hex );
            router_first = ins.second && router_nodes_.size() == 1;
        }
        if ( router_first )
        {
            // router 首见：撤回已下发给异系统 publisher 的 SUB（数据改经
            // router 扇出，DESIGN §18.2；未收到过 UNSUB 的对端幂等忽略）
            retractCrossSystemSubs();
        }
        bool interest = n_router && !reg.allLocal().empty();
        if ( !interest && n.pub_topics.empty() && n.sub_patterns.empty() )
        {
            return;  // 对端主题超限仅带 digest（M1 不做 digest 粗筛建连）
        }
        if ( !interest )
        for ( auto& s : reg.allLocal() )
        {
            for ( auto& t : n.pub_topics )
            {
                if ( s->matcher.match( t ) )
                {
                    interest = true;
                    break;
                }
            }
            if ( interest )
            {
                break;
            }
        }
        if ( !interest )
        {
            // RPC 客户端视角：本机关心的服务名 × 对端 pub（服务名经
            // syncRegistryTopics 通告为 pub）也算兴趣 → 客户端主动拨 server，
            // 消除“仅 server 拨客户端”的单侧可达竞态（DESIGN §8）。
            std::lock_guard<std::mutex> lk( rpc_m );
            for ( auto& svc : rpc_client_svcs_ )
            {
                for ( auto& t : n.pub_topics )
                {
                    if ( core::TopicMatcher::matches( svc, t ) )
                    {
                        interest = true;
                        break;
                    }
                }
                if ( interest )
                {
                    break;
                }
            }
        }
        if ( !interest )
        {
            // router 聚合视图（DESIGN §18.3）：本节点作为固定 relay，已聚合的
            // 远端订阅集 × 对端 pub_topics 也算兴趣 → 拨号上游 publisher。
            for ( auto& pat : reg.allRemotePatterns() )
            {
                for ( auto& t : n.pub_topics )
                {
                    if ( core::TopicMatcher::matches( pat, t ) )
                    {
                        interest = true;
                        break;
                    }
                }
                if ( interest )
                {
                    break;
                }
            }
        }
        if ( !interest )
        {
            // pub 兴趣判定只用携带 Host 位的发布：RemoteOnly 发布不参与
            // 同机建连（PubScope 契约；本段为同机/跨机 beacon 通用判定，
            // 同机对端需 Host 位，此处与 hostLocalPubs 语义一致）。
            std::vector<std::string> pubs = reg.hostLocalPubs();
            {
                std::lock_guard<std::mutex> lk( rpc_m );
                for ( auto& kv : rpc_services )
                {
                    pubs.push_back( kv.first );
                }
            }
            for ( auto& p : pubs )
            {
                for ( auto& sp : n.sub_patterns )
                {
                    if ( core::TopicMatcher::matches( sp, p ) )
                    {
                        interest = true;
                        break;
                    }
                }
                if ( interest )
                {
                    break;
                }
            }
        }
        if ( !interest )
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lk( peers_m );
            if ( peers.count( n.uuid_hex ) != 0 )
            {
                return;  // 已连接
            }
        }
        // 聚合入口（DESIGN §18.2）：业务节点对同系统 router 恒为“消费侧”，
        // 由业务节点无条件拨号、不受发起方裁决约束——router 侧对纯 subscriber
        // 的 beacon 可能算不出兴趣，若按 uuid 裁决会出现双方都不拨号的建连
        // 死锁。重复拨号/互拨由 transport 在途去重与 §13.3 静默关闭兜底。
        if ( n_router )
        {
            if ( tcp && n.ctrl_port != 0 )
            {
                tcp->connect( n.ctrl_ip, n.ctrl_port );
            }
        }
        else
        {
            bool i_should_dial = false;
            if ( ctx.uuid_hex < n.uuid_hex )
            {
                i_should_dial = ( n.ctrl_port != 0 );
            }
            else
            {
                i_should_dial = ( ctx.tcp_port == 0 && n.ctrl_port != 0 );
            }
            if ( i_should_dial && tcp )
            {
                tcp->connect( n.ctrl_ip, n.ctrl_port );
            }
        }
        // 匹配回发快路径：对首见 (uuid, topics_version) 单播回发自身通告
        {
            std::lock_guard<std::mutex> lk( ann_m );
            auto it = ann_seen_.find( n.uuid_hex );
            if ( it == ann_seen_.end() || it->second != n.topics_version )
            {
                ann_seen_[ n.uuid_hex ] = n.topics_version;
                if ( discovery )
                {
                    discovery->pokeUnicast( n.ctrl_ip, n.src_port );
                }
            }
        }
    }

    static int parseErrnoFromText( const std::string& raw )
    {
        const auto pos = raw.find( "errno=" );
        if ( pos == std::string::npos )
        {
            return 0;
        }
        return std::atoi( raw.c_str() + pos + 6 );
    }

    static ErrorCode mapRegistryErrorCode( const std::string& raw )
    {
        if ( raw.find( "slots exhausted" ) != std::string::npos )
        {
            return ErrorCode::RegistryNoSpace;
        }
        const int e = parseErrnoFromText( raw );
        if ( e == EACCES || e == EPERM )
        {
            return ErrorCode::RegistryPermissionDenied;
        }
        if ( e == ENOSPC )
        {
            return ErrorCode::RegistryNoSpace;
        }
        return ErrorCode::RegistryUnavailable;
    }

    std::string buildRegistryFailureDetail( const std::string& path,
                                            const std::string& raw,
                                            const std::string& policy ) const
    {
        const char* env = std::getenv( "YYMW_REGISTRY_DIR" );
        const std::string env_str =
            ( env != nullptr && env[ 0 ] != '\0' ) ? env : "<unset>";
        const int e = parseErrnoFromText( raw );
        std::string err_str;
        if ( e != 0 )
        {
            err_str = std::to_string( e ) + "(" + std::strerror( e ) + ")";
        }
        else
        {
            err_str = "0(unknown)";
        }
#if defined( __ANDROID__ )
        const char* plat = "android";
#elif defined( _WIN32 )
        const char* plat = "windows";
#elif defined( __QNXNTO__ )
        const char* plat = "qnx";
#else
        const char* plat = "linux";
#endif
        std::string d;
        d += "registry 打开失败: resolved_path=" + path;
        d += " policy=" + policy + " platform=" + plat;
        d += " segment_dir="
             + ( config.registry.segment_dir.empty()
                     ? std::string( "<unset>" )
                     : config.registry.segment_dir );
        d += " env.YYMW_REGISTRY_DIR=" + env_str;
        d += " errno=" + err_str;
        d += " raw=" + ( raw.empty() ? std::string( "unknown" ) : raw );
        d += " 影响: 同机零配置自动发现/自动拨号不可用；scope=local 下同机发现"
             "完全中断（跨机 router.peers 仍可用）；scope=all 下跨机 beacon 与"
             "已配置的静态 TCP 连接不受影响";
        d += " 建议: ① 确认目录存在且当前 UID 具备 rwx、SELinux 允许；"
             "② 让所有同机进程使用同一 segment_dir 与 segment_name，且不要给"
             "不同区设置不同 host_id；③ 跨权限区无共享可写目录时改用 "
             "registry.startup_policy=\"fallback\"（Loopback Directory）；"
             "④ 或接受降级改用显式 connect_endpoint / router.peers";
        return d;
    }

    // 构造并尝试打开全局注册表：initialize 首次同步调用与 autoconn 守护线程
    // 退避重试共用。open() 可能因 flock/创建等待阻塞，故 registry_m_ 只在
    // 最终发布 unique_ptr 时短暂持有，绝不在 open() 期间持锁。成功后立即
    // syncRegistryTopics() 补登记启动期/故障空窗期积累的全部主题，否则注册
    // 表虽恢复，槽内 pub/sub 为空，自动匹配仍失败（现象依旧是"等首帧"）。
    bool ensureRegistry()
    {
        if ( !config.registry.enabled )
        {
            return false;
        }
        {
            std::lock_guard<std::mutex> lk( registry_m_ );
            if ( registry && registry->active() )
            {
                return true;
            }
        }

        core::ShmGlobalRegistry::Options ro;
        ro.segment_name = config.registry.segment_name;
        ro.segment_dir  = config.registry.segment_dir;
        ro.max_nodes    = config.registry.max_nodes;
        ro.heartbeat_ms = config.registry.heartbeat_ms;
        ro.dead_ms      = config.registry.dead_ms;
        core::LocalNodeReg self;
        self.node_id   = ctx.uuid_hex;
        self.name      = ctx.name;
        self.host_id   = ctx.host_id;
        self.caps      = ctx.caps;
        self.ctrl_port = ctx.tcp_port;
        self.udp_port  = ctx.udp_port;

        auto reg = std::make_unique<core::ShmGlobalRegistry>();
        reg->setDeadCallback(
            [ this ]( const std::string& node )
            {
                onPeerDown( node );  // 与 TCP 断开经 peers 映射天然去重
            } );
        // 运行期自身槽位被清零/段被重建后，由注册表心跳线程回调补写主题。
        reg->setRetopicsCallback( [ this ] { syncRegistryTopics(); } );

        if ( !reg->open( ro, self ) )
        {
            const std::string why  = reg->lastError();
            const std::string path = reg->path();
            const std::string detail = buildRegistryFailureDetail(
                path, why, config.registry.startup_policy );
            {
                std::lock_guard<std::mutex> lk( error_m_ );
                registry_last_path_  = path;
                registry_last_error_ = detail;
                registry_failure_.code   = mapRegistryErrorCode( why );
                registry_failure_.detail = detail;
            }
            YYMW_CORE_LOG( 0,
                           "registry: 打开全局注册表失败（path=%s，%s）→ "
                           "autoconn 守护将按退避策略重试",
                           path.c_str(),
                           why.empty() ? "unknown" : why.c_str() );
            if ( discovery_scope_local )
            {
                YYMW_CORE_LOG( 0,
                               "discovery.scope=local 依赖 registry 作为同机"
                               "发现唯一通道，注册表不可用期间自动建连暂停，"
                               "重试成功后自动恢复" );
            }
            return false;  // reg 析构；open 失败时心跳线程尚未启动
        }

        const bool is_retry = registry_retry_delay_ms_ > 0;
        {
            std::lock_guard<std::mutex> lk( registry_m_ );
            registry = std::move( reg );
            if ( is_retry )
            {
                ++registry_reopens_;  // 与 stats() 的锁内读取互斥
            }
        }
        {
            std::lock_guard<std::mutex> lk( error_m_ );
            registry_last_path_ = registry->path();
            registry_last_error_.clear();
            registry_failure_ = {};
        }
        registry_retry_delay_ms_ = 0;
        registry_next_retry_ms_  = 0;
        YYMW_CORE_LOG( 2,
                       "registry: 已打开 path=%s size=%zu slots=%u "
                       "auto_connect=%d%s",
                       registry->path().c_str(),
                       registry->mappedSize(),
                       registry->slotCount(),
                       config.registry.auto_connect ? 1 : 0,
                       is_retry ? "（退避重试成功，已补登记主题）" : "" );
        syncRegistryTopics();
        return true;
    }

    void autoconnLoop()
    {
        const std::uint32_t period = config.registry.heartbeat_ms > 200
                                         ? config.registry.heartbeat_ms
                                         : 200;
        const std::uint32_t retry_init = config.registry.retry_initial_ms;
        std::uint32_t retry_max        = config.registry.retry_max_ms;
        if ( retry_max < retry_init )
        {
            retry_max = retry_init;
        }
        while ( !autoconn_stop_.load() )
        {
            for ( std::uint32_t s = 0; s < period && !autoconn_stop_.load();
                  s += 20 )
            {
                pal::sleepMs( 20 );
            }
            if ( autoconn_stop_.load() )
            {
                break;
            }

            bool alive = false;
            {
                std::lock_guard<std::mutex> lk( registry_m_ );
                alive = ( registry && registry->active() );
            }

            // 打开失败退避重试：1s→2s→4s…→retry_max 封顶，成功后
            // ensureRegistry 内部补登记主题，扫描在下半轮自然恢复。
            if ( !alive && retry_init > 0 )
            {
                const std::uint64_t now = pal::nowMs();
                if ( registry_retry_delay_ms_ == 0 )
                {
                    registry_retry_delay_ms_ = retry_init;
                    registry_next_retry_ms_  = now + retry_init;
                }
                if ( now >= registry_next_retry_ms_ )
                {
                    if ( ensureRegistry() )
                    {
                        alive = true;
                    }
                    else
                    {
                        std::uint32_t d = registry_retry_delay_ms_;
                        if ( d == 0 )
                        {
                            d = retry_init;
                        }
                        d = ( d >= retry_max ) ? retry_max
                                              : ( d * 2 > retry_max
                                                      ? retry_max
                                                      : d * 2 );
                        registry_retry_delay_ms_ = d;
                        registry_next_retry_ms_  = pal::nowMs() + d;
                    }
                }
            }

            const bool dir_ready = ldb && ldb->ready();
            if ( ( alive || dir_ready ) && config.registry.auto_connect )
            {
                autoconnectScan();
            }
        }
    }

    // 零拷贝发布：同机远端发送描述符帧，异机远端（fallback_copy）发送字节拷贝，
    // 本进程内订阅直接 attach 投递。返回是否至少送达一路。DESIGN §7。
    // scope 位过滤：InProc 位关闭时跳过本进程投递，Host 位关闭时跳过同机
    // 对端，Remote 位关闭时跳过异机对端（拷贝回退也按位跳过）。
    bool routePublishShm( const std::string& topic,
                          ShmBuffer& buf,
                          PubScope scope = PubScope::All )
    {
        yyshm::Descriptor desc {};
        void* p         = nullptr;
        std::size_t len = 0;
        if ( !detail::ShmBufferAccess::inspect( buf, &desc, &p, &len ) )
        {
            return false;
        }
        const bool want_inproc = hasScope( scope, PubScope::InProc );
        const bool want_host   = hasScope( scope, PubScope::Host );
        const bool want_remote = hasScope( scope, PubScope::Remote );
        const std::uint64_t seq      = router->nextSeq();
        const std::string desc_bytes = core::ShmPlane::serializeDesc( desc );

        // 1) 同机远端：仅搬运描述符（零拷贝）。
        Frame f;
        f.type    = core::MSG_SHM_DATA;
        f.seq     = seq;
        f.topic   = topic;
        f.payload = core::encodeShmPayload(
            ctx.uuid_hex, desc_bytes.data(), desc_bytes.size() );
        const std::string shm_frame = core::encodeFrame( f );

        // 2) 异机远端：回退拷贝（对端无法 attach 本机的 POSIX 段）。
        // 仅当确实存在非 SHM 对端时才构造 copy_frame（整帧 memcpy + CRC32），
        // 同机全 SHM 场景直接跳过，避免每帧白算 4MB 无效帧。
        const bool fallback = config.shm.fallback_copy;

        auto peers_list = reg.peersMatching( topic );
        std::string copy_frame;
        bool copy_frame_ready = false;
        for ( auto& peer : peers_list )
        {
            // 同机且对端通告 kCapShm → 仅搬运描述符；否则（异机或同机不支持
            // SHM）在 fallback_copy 开启时回退拷贝。
            bool use_shm = false;
            {
                std::lock_guard<std::mutex> lk( peers_m );
                auto it = peers.find( peer );
                if ( it != peers.end() && it->second.host_id == ctx.host_id
                     && ( it->second.caps & core::kCapShm ) )
                {
                    use_shm = true;
                }
            }
            const bool same_host_peer = use_shm
                || [ this, &peer ]()
                  {
                      std::lock_guard<std::mutex> lk( peers_m );
                      auto it = peers.find( peer );
                      return it != peers.end()
                             && it->second.host_id == ctx.host_id;
                  }();
            // scope 位过滤：同机对端需 Host 位，异机对端需 Remote 位。
            if ( same_host_peer ? !want_host : !want_remote )
            {
                continue;
            }
            // 同机对端描述符/拷贝帧优先走 UDS（DESIGN §6.2），失败回退 TCP。
            if ( use_shm )
            {
                if ( ipcReadyFor( peer )
                     && ipc->sendToNode( peer, shm_frame ) )
                {
                    continue;
                }
                if ( tcp )
                {
                    tcp->sendToNode( peer, shm_frame );
                }
            }
            else if ( fallback )
            {
                if ( !copy_frame_ready )
                {
                    Frame c;
                    c.type  = core::MSG_DATA;
                    c.seq   = seq;
                    c.topic = topic;
                    c.payload =
                        core::encodeDataPayload( ctx.uuid_hex, p, len );
                    copy_frame       = core::encodeFrame( c );
                    copy_frame_ready = true;
                }
                if ( ipcReadyFor( peer )
                     && ipc->sendToNode( peer, copy_frame ) )
                {
                    continue;
                }
                if ( tcp )
                {
                    tcp->sendToNode( peer, copy_frame );
                }
            }
        }

        // 3) 本进程内订阅者：attach 刚写入的 slot（引用 +1），去重后投递；
        //    InProc 位关闭时跳过本进程投递。
        if ( want_inproc )
        {
            auto seg = shm->attach( desc );
            if ( seg )
            {
                router->deliverShmLocal( topic, seg, ctx.uuid_hex, seq );
            }
        }
        shm->notePublished();
        return true;
    }

    void sendControl( const std::string& node_id,
                       std::uint8_t type,
                       const std::string& pattern,
                       const std::string& payload )
    {
        if ( !tcp )
        {
            return;
        }
        Frame f;
        f.type    = type;
        f.topic   = pattern;
        f.payload = payload;
        tcp->sendToNode( node_id, core::encodeFrame( f ) );
    }

    void replaySubsTo( const std::string& node_id )
    {
        auto subs = reg.allLocal();
        for ( auto& s : subs )
        {
            if ( s )
            {
                sendControl( node_id,
                             core::MSG_SUB,
                             s->pattern,
                             core::encodeSub( s->pattern,
                                              s->qos.reliability,
                                              s->qos.transports,
                                              s->qos.priority,
                                              s->qos.deadline_ms ) );
            }
        }
        // router（DESIGN §18.3）：向异系统上游节点额外重放聚合的远端订阅集。
        // scope=local 链式形态（DESIGN §18.7）：同系统 publisher 建连时按其
        // 注册表 pub 过滤后重放聚合集——无 beacon 时 publisher 与 router 的
        // 建连虽由注册表兴趣匹配驱动，但 SUB 必须由 router 侧显式下发，
        // publisher 才会向 router 送数据。
        if ( relay_active )
        {
            std::string peer_system;
            {
                std::lock_guard<std::mutex> lk( peers_m );
                auto it = peers.find( node_id );
                if ( it != peers.end() )
                {
                    peer_system = it->second.system_id;
                }
            }
            const bool cross_system = peer_system != ctx.system_id;
            const bool local_chain =
                discovery_scope_local && peer_system == ctx.system_id;
            if ( cross_system || local_chain )
            {
                std::vector<std::string> peer_pubs;
                if ( local_chain )
                {
                    peer_pubs = registryPubTopicsOf( node_id );
                }
                for ( auto& pat : reg.allRemotePatterns() )
                {
                    if ( local_chain )
                    {
                        bool pub_match = false;
                        for ( auto& pt : peer_pubs )
                        {
                            if ( core::TopicMatcher::matches( pat, pt ) )
                            {
                                pub_match = true;
                                break;
                            }
                        }
                        if ( !pub_match )
                        {
                            continue;
                        }
                    }
                    SubInfo q;
                    q.pattern = pat;
                    sendControl( node_id,
                                 core::MSG_SUB,
                                 pat,
                                 core::encodeSub( q.pattern,
                                                  q.reliability,
                                                  q.transports,
                                                  q.priority,
                                                  q.deadline_ms ) );
                }
            }
        }
    }

    // 查询本机对端在注册表槽内通告的发布主题（链式拓扑 publisher 匹配用，
    // DESIGN §18.7）。注册表未激活或对端不在本机 → 空列表。
    std::vector<std::string> registryPubTopicsOf( const std::string& node_id )
    {
        std::vector<std::string> out;
        std::vector<LocalNodeInfo> nodes;
        {
            std::lock_guard<std::mutex> lk( registry_m_ );
            if ( !registry || !registry->active() )
            {
                return out;
            }
            nodes = registry->listAlive();
        }
        for ( auto& n : nodes )
        {
            if ( n.node_id == node_id )
            {
                out = std::move( n.publish_topics );
                break;
            }
        }
        return out;
    }

    // router 聚合转发（DESIGN §18.3/§18.7）：下游 SUB/UNSUB 只向上游（异
    // 系统、非 router 自身、非声明该 SUB 的来源对端 origin）重发，避免
    // router 链上的 SUB 回声。scope=local 链式形态（§18.7）额外通知本系统
    // 已连且注册表 pub 命中的 publisher——无 beacon 时这是数据进入 router
    // 链的唯一入口。
    void propagateSubUpstream( const SubInfo& s, const std::string& origin )
    {
        std::string payload = core::encodeSub( s.pattern,
                                               s.reliability,
                                               s.transports,
                                               s.priority,
                                               s.deadline_ms );
        std::vector<std::string> targets;
        std::vector<std::string> local_pubs;
        {
            std::lock_guard<std::mutex> lk( peers_m );
            for ( auto& kv : peers )
            {
                if ( kv.second.system_id != ctx.system_id
                     && kv.first != origin )
                {
                    targets.push_back( kv.first );
                }
                else if (
                    discovery_scope_local
                    && kv.second.system_id == ctx.system_id
                    && kv.first != origin )
                {
                    local_pubs.push_back( kv.first );
                }
            }
        }
        for ( auto& t : targets )
        {
            sendControl( t, core::MSG_SUB, s.pattern, payload );
        }
        // 本系统 publisher（按注册表 pub 过滤，订阅者不收 SUB 噪声）
        for ( auto& t : local_pubs )
        {
            bool pub_match = false;
            for ( auto& pt : registryPubTopicsOf( t ) )
            {
                if ( core::TopicMatcher::matches( s.pattern, pt ) )
                {
                    pub_match = true;
                    break;
                }
            }
            if ( pub_match )
            {
                sendControl( t, core::MSG_SUB, s.pattern, payload );
            }
        }
    }

    void propagateUnsubUpstream( const std::string& pattern,
                                 const std::string& origin )
    {
        std::string payload = core::encodeUnsub( pattern );
        std::vector<std::string> targets;
        std::vector<std::string> local_pubs;
        {
            std::lock_guard<std::mutex> lk( peers_m );
            for ( auto& kv : peers )
            {
                if ( kv.second.system_id != ctx.system_id
                     && kv.first != origin )
                {
                    targets.push_back( kv.first );
                }
                else if (
                    discovery_scope_local
                    && kv.second.system_id == ctx.system_id
                    && kv.first != origin )
                {
                    local_pubs.push_back( kv.first );
                }
            }
        }
        for ( auto& t : targets )
        {
            sendControl( t, core::MSG_UNSUB, pattern, payload );
        }
        for ( auto& t : local_pubs )
        {
            bool pub_match = false;
            for ( auto& pt : registryPubTopicsOf( t ) )
            {
                if ( core::TopicMatcher::matches( pattern, pt ) )
                {
                    pub_match = true;
                    break;
                }
            }
            if ( pub_match )
            {
                sendControl( t, core::MSG_UNSUB, pattern, payload );
            }
        }
    }

    // router 数据接收入（Router::onData 去重后回调，DESIGN §18.3/§18.4）：
    // 1) 历史回看写入；2) 固定 relay 扇出给已声明 SUB 的其他对端（(src_uuid,
    //    seq) 透传，接收端 DedupWindow 吸收与直连并行期的重复）。
    void onIngestData( const std::string& from_node,
                        const std::string& src,
                        const Frame& f,
                        const std::string& body )
    {
        const std::uint64_t now = pal::nowMs();
        if ( history )
        {
            for ( auto& m : hist_matchers_ )
            {
                if ( m.match( f.topic ) )
                {
                    history->put( f.topic, src, f.seq, now, body.data(), body.size() );
                    break;
                }
            }
        }
        if ( !relay_active )
        {
            return;
        }
        auto targets = reg.peersMatching( f.topic );
        // 排除上游来源链路对端，防回环
        targets.erase( std::remove( targets.begin(), targets.end(), from_node ), targets.end() );
        if ( targets.empty() )
        {
            return;
        }
        // 拷贝帧预先编一份（各目标相同，(src, seq) 透传）；SHM 描述符路径失败/跨机
        // 目标均用它。
        Frame c;
        c.type    = core::MSG_DATA;
        c.seq     = f.seq;
        c.topic   = f.topic;
        c.payload = core::encodeDataPayload( src, body.data(), body.size() );
        const std::string data_frame = core::encodeFrame( c );
        // 同机且对端 kCapShm 且帧足够大（≥ shm.threshold）：写一次 SHM，逐 peer
        // 发描述符（与 routePublishShm 同门限；小帧/分块帧拷贝转发，避免为几
        // 十字节分配池 slot 带来的复用竞态，DESIGN §18.3）
        std::string shm_frame;
        bool shm_ready = false;
        yyshm::Descriptor shm_desc {};
        bool shm_desc_valid = false;
        const bool big_enough = !shm || body.size() >= shm->threshold();
        const bool want_shm = config.relay.fanout == "shm" && shm && shm->enabled() && big_enough && ( ctx.caps & core::kCapShm ) != 0;
        for ( auto& peer : targets )
        {
            bool same_host = false;
            bool peer_shm  = false;
            {
                std::lock_guard<std::mutex> lk( peers_m );
                auto it = peers.find( peer );
                if ( it == peers.end() )
                {
                    continue;  // 已断开：本次扇出跳过
                }
                same_host = it->second.host_id == ctx.host_id;
                peer_shm  = same_host && ( it->second.caps & core::kCapShm ) != 0;
            }
            bool sent = false;
            if ( want_shm && peer_shm )
            {
                if ( !shm_ready )
                {
                    shm_ready = true;
                    void* ptr = nullptr;
                    if ( auto* prov = shm->provider() ;
                         prov != nullptr
                         && prov->allocate( body.size(), shm_desc, &ptr )
                         && ptr != nullptr )
                    {
                        std::memcpy( ptr, body.data(), body.size() );
                        shm_desc_valid = true;
                        const std::string desc_bytes = core::ShmPlane::serializeDesc( shm_desc );
                        Frame d;
                        d.type    = core::MSG_SHM_DATA;
                        d.seq     = f.seq;
                        d.topic   = f.topic;
                        d.payload = core::encodeShmPayload( src, desc_bytes.data(), desc_bytes.size() );
                        shm_frame = core::encodeFrame( d );
                    }
                    else
                    {
                        relay_shm_alloc_fail_.fetch_add( 1, std::memory_order_relaxed );
                    }
                }
                if ( shm_desc_valid && !shm_frame.empty() )
                {
                    sent = ( ipcReadyFor( peer ) && ipc->sendToNode( peer, shm_frame ) )
                           || tcp->sendToNode( peer, shm_frame );
                }
            }
            if ( !sent )
            {
                sent = ( ipcReadyFor( peer ) && ipc->sendToNode( peer, data_frame ) )
                       || tcp->sendToNode( peer, data_frame );
            }
            if ( sent )
            {
                relay_fanout_sent_.fetch_add( 1, std::memory_order_relaxed );
            }
            else
            {
                relay_fanout_dropped_.fetch_add( 1, std::memory_order_relaxed );
            }
        }
        // 描述符已发送：归还 slot（池延迟回收 + 引用计数给读者留窗口，与
        // ShmBuffer 发布路径同语义，DESIGN §7.3）
        if ( shm_desc_valid && shm && shm->provider() )
        {
            shm->provider()->deallocate( shm_desc );
        }
    }

    void broadcastSub( const std::string& pattern, const SubInfo& q )
    {
        if ( !tcp )
        {
            return;
        }
        std::string payload = core::encodeSub(
            pattern, q.reliability, q.transports, q.priority, q.deadline_ms );
        for ( auto& node_id : tcp->connectedNodes() )
        {
            if ( subSuppressedFor( node_id ) )
            {
                continue;  // router 可见期不向异系统 publisher 下发 SUB（§18.2）
            }
            sendControl( node_id, core::MSG_SUB, pattern, payload );
        }
    }

    void broadcastUnsub( const std::string& pattern )
    {
        if ( !tcp )
        {
            return;
        }
        std::string payload = core::encodeUnsub( pattern );
        for ( auto& node_id : tcp->connectedNodes() )
        {
            if ( subSuppressedFor( node_id ) )
            {
                continue;
            }
            sendControl( node_id, core::MSG_UNSUB, pattern, payload );
        }
    }

    // 单入口收敛（DESIGN §18.2）：业务节点（非 router）且本系统可见 router 时，
    // 不把 pub/sub 的 SUB 下发给异系统非 router 对端；数据改经 router 扇出。
    // 连接本身保留（RPC/诊断不受影响）；向 router 自身照常下发。
    bool subSuppressedFor( const std::string& node_id )
    {
        if ( is_router || !routerVisible() )
        {
            return false;
        }
        std::lock_guard<std::mutex> lk( peers_m );
        auto it = peers.find( node_id );
        if ( it == peers.end() )
        {
            return false;
        }
        if ( ( it->second.caps & core::kCapRouter ) != 0 )
        {
            return false;
        }
        return it->second.system_id != ctx.system_id;
    }

    // router 刚可见（首见）：对已进入“抑制期”的异系统非 router 对端补发
    // UNSUB，撤回此前直连下发的 SUB（DESIGN §18.2；晚于此的 SUB 本就不会
    // 再经 subSuppressedFor 下发）。
    void retractCrossSystemSubs()
    {
        if ( is_router || !tcp )
        {
            return;
        }
        auto subs = reg.allLocal();
        if ( subs.empty() )
        {
            return;
        }
        for ( auto& node_id : tcp->connectedNodes() )
        {
            if ( !subSuppressedFor( node_id ) )
            {
                continue;
            }
            for ( auto& s : subs )
            {
                if ( s )
                {
                    sendControl( node_id,
                                 core::MSG_UNSUB,
                                 s->pattern,
                                 core::encodeUnsub( s->pattern ) );
                }
            }
        }
    }

    // router 离开本系统可见集合（判死/leave）：若成为最后一个，业务节点把
    // SUB 直连重放回异系统 publisher（direct_fallback 退化，DESIGN §18.2）。
    void forgetRouter( const std::string& node_id )
    {
        bool became_empty = false;
        {
            std::lock_guard<std::mutex> lk( rt_m );
            if ( router_nodes_.erase( node_id ) != 0 )
            {
                became_empty = router_nodes_.empty();
            }
        }
        if ( !became_empty || is_router
             || !config.relay.enabled || !config.relay.direct_fallback )
        {
            return;
        }
        for ( auto& kv : peersSnapshot() )
        {
            if ( kv.second.system_id != ctx.system_id
                 && ( kv.second.caps & core::kCapRouter ) == 0 )
            {
                replaySubsTo( kv.first );
                relay_direct_fallback_.fetch_add( 1,
                                                  std::memory_order_relaxed );
            }
        }
    }

    void onPeerUp( const std::string& node_id,
                     const std::string& name,
                     const std::string& host_id,
                     std::uint32_t caps,
                     const std::string& endpoint,
                     const std::string& remote_ip,
                     const std::string& udp_endpoint,
                     const std::string& ipc_endpoint,
                     const std::string& system_id )
    {
        // 连接层 ACL（DESIGN §12 生效点 2）：节点名 + 来源 IP
        // 校验，拒绝即关闭。
        if ( !acl.allowPeer( name, remote_ip ) )
        {
            YYMW_CORE_LOG( 1,
                           "acl: peer %s(%s) denied by node/ip rule, closing",
                           name.c_str(),
                           remote_ip.c_str() );
            if ( tcp )
            {
                tcp->closeNode( node_id );
            }
            return;
        }
        {
            std::lock_guard<std::mutex> lk( peers_m );
            PeerRuntime pr;
            pr.node_id       = node_id;
            pr.host_id       = host_id;
            pr.system_id     = system_id.empty() ? host_id : system_id;
            pr.caps          = caps;
            pr.endpoint      = endpoint;
            peers[ node_id ] = pr;
        }
        // router 可见性登记（DESIGN §18.2）：caps 带 kCapRouter 且同系统 →
        // 记入可见集。beacon 之外的第二登记路径：scope=local（无 beacon，
        // §9.5）与静态 connect 场景。首见时撤回已下发异系统 publisher 的
        // 存量 SUB（数据改经 router 扇出）。
        if ( !is_router && ( caps & core::kCapRouter ) != 0 )
        {
            std::string peer_sys;
            {
                std::lock_guard<std::mutex> lk( peers_m );
                auto it = peers.find( node_id );
                if ( it != peers.end() )
                {
                    peer_sys = it->second.system_id;
                }
            }
            if ( peer_sys == ctx.system_id )
            {
                bool first_router = false;
                {
                    std::lock_guard<std::mutex> lk( rt_m );
                    auto ins = router_nodes_.insert( node_id );
                    first_router = ins.second && router_nodes_.size() == 1;
                }
                // 首见 router：撤回已下发异系统 publisher 的存量 SUB。
                // 注意 retractCrossSystemSubs → subSuppressedFor →
                // routerVisible() 会再取 rt_m，必须在锁外调用（非递归锁）。
                if ( first_router )
                {
                    retractCrossSystemSubs();
                }
            }
        }
        // 依据 HELLO 通告的 UDP 端点登记数据报对端地址（通告 IP 为通配时用 TCP
        // 远端 IP 兜底）。
        registerUdpPeer( node_id, udp_endpoint, remote_ip );
        // 同机且对端通告 UDS 端点 → 登记 IPC 对端（后续数据帧走 UDS，DESIGN
        // §6.2）。
        if ( ipc && host_id == ctx.host_id && ( caps & core::kCapIpc ) != 0
             && !ipc_endpoint.empty() )
        {
            ipc->addPeer( node_id, stripScheme( ipc_endpoint ) );
        }
        // 建连后重放本机订阅，保证"订阅先于/晚于建连"竞态均可组网（DESIGN
        // §13.3）；单入口收敛期对异系统非 router 对端跳过（§18.2）。
        if ( !subSuppressedFor( node_id ) )
        {
            replaySubsTo( node_id );
        }
        // 建连后向新对端通告本机全部 RPC 服务（DESIGN §8/§13.3）
        replaySvcsTo( node_id );

        // 对端上线事件（不依赖 discovery_enabled；LINK_MONITOR §4.4）
        {
            PeerEventCallback ev;
            {
                std::lock_guard<std::mutex> lk( pev_m );
                ev = on_peer_event;
            }
            if ( ev )
            {
                PeerEventInfo ei;
                ei.node_id = node_id;
                ei.name    = name;
                ev( PeerEventKind::Up, ei );
            }
        }

        if ( discovery_enabled.load() )
        {
            PeerAliveHandler cb;
            {
                std::lock_guard<std::mutex> lk( disc_m );
                cb = on_alive;
            }
            if ( cb )
            {
                PeerInfo pi;
                pi.node_id   = node_id;
                pi.host_id   = host_id;
                pi.scope     = ( host_id == ctx.host_id ) ? "local" : "remote";
                pi.plane     = ( pi.scope == "local" ) ? "shm" : "net";
                pi.transport = "tcp";
                pi.endpoint  = endpoint;
                pi.metadata  = metadataOf( node_id );
                cb( pi );
            }
        }
    }

    // 链路状态变化（DESIGN LINK_MONITOR §4.5）：down → 秒级上报 + 暂停拨号；
    // up → 重触发启动握手（注册表扫描 + beacon 通告 + 持久目标重拨）。
    void onLinkState( Reachability r, const NetworkStatus& s )
    {
        (void)r;
        const bool down = !s.link_up;
        const bool prev = link_down_.exchange( down );
        if ( down && !prev )
        {
            YYMW_CORE_LOG( 1,
                           "link monitor: link down (%s), dropping remote"
                           " peers",
                           s.detail.c_str() );
            last_transport_error_.store( static_cast<std::uint32_t>(
                ErrorCode::TransportLinkDown ) );
            if ( tcp )
            {
                tcp->setDialPaused( true );
                // 仅断开跨机对端：同机（loopback/UDS/SHM）路径不受网线影响
                for ( auto& kv : peersSnapshot() )
                {
                    if ( kv.second.host_id != ctx.host_id )
                    {
                        tcp->dropNode( kv.first,
                                        "link_down",
                                        ErrorCode::TransportLinkDown );
                    }
                }
            }
        }
        else if ( !down && prev )
        {
            YYMW_CORE_LOG( 1,
                           "link monitor: link up, re-triggering startup"
                           " handshake" );
            if ( tcp )
            {
                tcp->setDialPaused( false );
                tcp->redialPersistent();  // 静态目标：清退避立即重拨
            }
            autoconnectScan();  // 零配置同机路径：重放注册表扫描建连
            if ( discovery && discovery->running() )
            {
                discovery->poke();  // 零配置跨机路径：立即补发 beacon 通告
            }
        }
    }

    std::vector<std::pair<std::string, PeerRuntime>> peersSnapshot()
    {
        std::vector<std::pair<std::string, PeerRuntime>> out;
        std::lock_guard<std::mutex> lk( peers_m );
        out.reserve( peers.size() );
        for ( auto& kv : peers )
        {
            out.emplace_back( kv.first, kv.second );
        }
        return out;
    }

    void onPeerDown( const std::string& node_id,
                       const std::string& reason = "disconnect",
                       ErrorCode code = ErrorCode::TransportDisconnected )
    {
        reg.clearRemote( node_id );
        dedup.forget( node_id );
        // router 对端断开：可能触发 direct_fallback 重放（DESIGN §18.2）
        forgetRouter( node_id );
        // RPC：该对端提供的所有服务下线，在途调用按 TransportError 结算（DESIGN
        // §8/§13.7）。
        removeNodeFromSvcs( node_id );
        if ( rpc_disp )
        {
            rpc_disp->failNode(
                node_id, RpcStatus::TransportError, "peer disconnected" );
        }
        if ( udp )
        {
            udp->removePeer( node_id );  // 不再向已断开的对端发数据报
        }
        if ( ipc )
        {
            ipc->removePeer( node_id );  // 同步摘除 UDS 对端登记
        }
        bool known = false;
        PeerRuntime pr;
        {
            std::lock_guard<std::mutex> lk( peers_m );
            auto it = peers.find( node_id );
            if ( it != peers.end() )
            {
                known = true;
                pr    = it->second;
                peers.erase( it );
            }
        }
        if ( !known )
        {
            return;
        }
        // BYE 优先（§3.0.1 要点 6）：gracefulClose 也带 "bye" 上报，此处
        // 兜底覆盖来自其它路径（如 registry 判死）的重复 down。
        std::string eff = reason;
        {
            std::lock_guard<std::mutex> lk( bye_m );
            if ( bye_nodes_.erase( node_id ) != 0 )
            {
                eff = "bye";
            }
        }
        if ( code != ErrorCode::Ok )
        {
            last_transport_error_.store(
                static_cast<std::uint32_t>( code ) );
        }
        // 对端事件（不依赖 discovery_enabled；LINK_MONITOR §4.4）
        PeerEventCallback ev;
        {
            std::lock_guard<std::mutex> lk( pev_m );
            ev = on_peer_event;
        }
        if ( ev )
        {
            PeerEventInfo ei;
            ei.node_id = node_id;
            ei.reason  = eff;
            ei.error   = code;
            ev( PeerEventKind::Down, ei );
        }
        if ( discovery_enabled.load() )
        {
            PeerDeadHandler cb;
            {
                std::lock_guard<std::mutex> lk( disc_m );
                cb = on_dead;
            }
            if ( cb )
            {
                PeerInfo pi;
                pi.node_id = node_id;
                pi.host_id = pr.host_id;
                pi.scope   = ( pr.host_id == ctx.host_id ) ? "local" : "remote";
                pi.plane   = ( pi.scope == "local" ) ? "shm" : "net";
                pi.transport = "tcp";
                pi.reason    = eff;
                pi.error     = code;
                cb( pi );
            }
        }
    }

    std::string metadataOf( const std::string& node_id )
    {
        std::lock_guard<std::mutex> lk( disc_m );
        auto it = disc_meta.find( node_id );
        return it != disc_meta.end() ? it->second : std::string();
    }

    // 解析对端 HELLO 的 udp_endpoint（"udp/ip:port"），登记到 UDP 传输。ip
    // 为空/0.0.0.0 时用 TCP 连接远端 IP 兜底；无 udp
    // 传输或解析失败则忽略（数据自动回退 TCP）。
    void registerUdpPeer( const std::string& node_id,
                            const std::string& udp_endpoint,
                            const std::string& remote_ip )
    {
        if ( !udp || udp_endpoint.empty() )
        {
            return;
        }
        std::string host;
        std::uint16_t port = 0;
        if ( !parseHostPort( stripScheme( udp_endpoint ), &host, &port )
             || port == 0 )
        {
            return;
        }
        if ( host.empty() || host == "0.0.0.0" )
        {
            host = remote_ip.empty() ? std::string( "127.0.0.1" ) : remote_ip;
        }
        udp->addPeer( node_id, host, port );
    }

    std::size_t peerCount() const
    {
        std::lock_guard<std::mutex> lk( peers_m );
        return peers.size();
    }

    // ---- router 内建服务（DESIGN §18.5；仅 is_router && control_services 注册）----
    // 文本行格式（--stats 直打），避免引入 JSON 序列化器；历史查询为紧凑
    // 二进制帧（payload 可能含视频关键帧等二进制数据，不可入文本）。
    std::string routerListNodesText()
    {
        std::string out = "peers:\n";
        for ( auto& kv : peersSnapshot() )
        {
            out += "node " + kv.first + " host=" + kv.second.host_id
                   + " system=" + kv.second.system_id
                   + " caps=0x" + [ & ]( std::uint32_t c )
                     {
                         static const char* d = "0123456789abcdef";
                         std::string s;
                         for ( int sh = 28; sh >= 0; sh -= 4 )
                             s.push_back( d[ ( c >> sh ) & 0xF ] );
                         return s;
                     }( kv.second.caps )
                   + " ep=" + kv.second.endpoint + "\n";
        }
        if ( discovery )
        {
            out += "discovered:\n";
            for ( auto& n : discovery->snapshot() )
            {
                out += "node " + n.uuid_hex + " name=" + n.name
                       + " host=" + n.host_id + " system=" + n.system_id
                       + " ctrl=" + n.ctrl_ip + ":" + std::to_string( n.ctrl_port )
                       + " caps=0x" + std::to_string( n.caps ) + "\n";
            }
        }
        return out;
    }

    std::string routerListTopicsText()
    {
        std::string out;
        for ( auto& t : reg.allLocalPubs() )
        {
            out += "pub " + t + " remote_subs="
                   + std::to_string( reg.peersMatching( t ).size() ) + "\n";
        }
        for ( auto& pat : reg.allRemotePatterns() )
        {
            out += "agg_sub " + pat + "\n";
        }
        return out;
    }

    std::string routerStatsText()
    {
        std::string out;
        out += "node=" + ctx.uuid_hex + " name=" + ctx.name
               + " host=" + ctx.host_id + " system=" + ctx.system_id + "\n";
        out += "role=router relay_active="
               + std::string( relay_active ? "1" : "0" ) + "\n";
        out += "peers=" + std::to_string( peerCount() )
               + " routers_visible=" + std::to_string( routerVisibleCount() )
               + "\n";
        if ( tcp )
        {
            out += "tcp_sent=" + std::to_string( tcp->sentFrames() )
                   + " tcp_recv=" + std::to_string( tcp->recvFrames() ) + "\n";
        }
        out += "relay_fanout_sent="
               + std::to_string( relay_fanout_sent_.load() )
               + " relay_fanout_dropped="
               + std::to_string( relay_fanout_dropped_.load() )
               + " relay_shm_alloc_fail="
               + std::to_string( relay_shm_alloc_fail_.load() )
               + " relay_direct_fallback="
               + std::to_string( relay_direct_fallback_.load() ) + "\n";
        if ( history )
        {
            out += "history_stored="
                   + std::to_string( historyPutCount() )
                   + " history_evicted="
                   + std::to_string( history->evicted() )
                   + " history_evicted_bytes="
                   + std::to_string( history->evictedBytes() )
                   + " history_rejected="
                   + std::to_string( history->rejected() )
                   + " history_chunked_skipped="
                   + std::to_string( history->chunkedSkipped() ) + "\n";
        }
        return out;
    }

    std::uint64_t historyPutCount()
    {
        // 存入数 = 当前条数 + 淘汰数（无独立计数器时的最小口径）
        std::uint64_t live = 0;
        for ( auto& b : history->backlog( std::string() ) )
        {
            live += b.count;
        }
        return live + history->evicted();
    }

    std::uint64_t routerVisibleCount()
    {
        std::lock_guard<std::mutex> lk( rt_m );
        return router_nodes_.size();
    }

    std::string routerBacklogText( const std::string& topic_filter )
    {
        if ( !history )
        {
            return "history disabled\n";
        }
        std::string out;
        for ( auto& b : history->backlog( topic_filter ) )
        {
            out += "topic=" + b.topic + " count=" + std::to_string( b.count )
                   + " bytes=" + std::to_string( b.bytes )
                   + " seq=[" + std::to_string( b.min_seq ) + ","
                   + std::to_string( b.max_seq ) + "] ts=["
                   + std::to_string( b.min_ts_ms ) + ","
                   + std::to_string( b.max_ts_ms ) + "]\n";
        }
        return out;
    }

    // QueryHistory 线格式（小端；str=u16 长度+字节）：
    //   req : str topic | u64 start_ms | u64 stop_ms | u64 before_seq
    //         | u32 limit | u8 last | u64 max_bytes
    //   resp: u8 truncated | u32 count
    //         | { str src_uuid | u64 seq | u64 ts_ms | u32 len | bytes }
    std::string routerQueryHistory( const std::string& req )
    {
        if ( !history )
        {
            return std::string( 1, '\x00' ) + std::string( 4, '\x00' );
        }
        core::HistoryQuery q;
        std::size_t off = 0;
        auto rd_str = [ & ]( std::string& dst ) -> bool
        {
            if ( off + 2 > req.size() )
                return false;
            std::uint16_t n = core::getU16le( req.data() + off );
            off += 2;
            if ( off + n > req.size() )
                return false;
            dst.assign( req.data() + off, n );
            off += n;
            return true;
        };
        auto rd_u64 = [ & ]( std::uint64_t& dst ) -> bool
        {
            if ( off + 8 > req.size() )
                return false;
            dst = core::getU64le( req.data() + off );
            off += 8;
            return true;
        };
        if ( !rd_str( q.topic ) || !rd_u64( q.start_ms )
             || !rd_u64( q.stop_ms ) || !rd_u64( q.before_seq ) )
        {
            return std::string( 1, '\x00' ) + std::string( 4, '\x00' );
        }
        if ( off + 4 <= req.size() )
        {
            q.limit = core::getU32le( req.data() + off );
            off += 4;
        }
        if ( off + 1 <= req.size() )
        {
            q.last_only = req[ off ] != 0;
            off += 1;
        }
        if ( off + 8 <= req.size() )
        {
            q.max_bytes = core::getU64le( req.data() + off );
        }
        auto res = history->query( q );
        std::string out;
        router_wire::putU8( out, res.truncated ? 1 : 0 );
        core::putU32le( out, static_cast<std::uint32_t>( res.entries.size() ) );
        for ( auto& e : res.entries )
        {
            router_wire::putStr16( out, e.src_uuid );
            core::putU64le( out, e.seq );
            core::putU64le( out, e.ts_ms );
            core::putU32le( out, static_cast<std::uint32_t>( e.payload.size() ) );
            out += e.payload;
        }
        return out;
    }

    void registerRouterServices()
    {
        registerService( "yymw.ctrl.ListNodes",
                         [ this ]( const std::string& )
                         { return routerListNodesText(); } );
        registerService( "yymw.ctrl.ListTopics",
                         [ this ]( const std::string& req )
                         { return routerListTopicsText(); } );
        registerService( "yymw.ctrl.GetStats",
                         [ this ]( const std::string& )
                         { return routerStatsText(); } );
        registerService( "yymw.router.ListBacklog",
                         [ this ]( const std::string& req )
                         { return routerBacklogText( req ); } );
        registerService( "yymw.router.QueryHistory",
                         [ this ]( const std::string& req )
                         { return routerQueryHistory( req ); } );
    }

    // ---- RPC 内部实现（M5）----
    void sendFrameTo( const std::string& node_id, const Frame& f )
    {
        if ( tcp )
        {
            tcp->sendToNode( node_id, core::encodeFrame( f ) );
        }
    }

    // 服务端：收到请求，交给 handler（在 rpc_lane
    // 上串行，不阻塞传输线程），应答原路返回。
    void handleRpcReq( const std::string& from_node, const Frame& f )
    {
        std::string src;
        std::string request;
        if ( !core::splitRpcReq( f.payload, src, request ) )
        {
            return;
        }
        std::function<std::string( const std::string& )> fn;
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            auto it = rpc_services.find( f.topic );
            if ( it != rpc_services.end() )
            {
                fn = it->second;
            }
        }
        const std::string service = f.topic;
        const std::uint32_t corr  = f.corr_id;
        // RPC ACL（DESIGN §12 生效点 5）：请求的 service 按 topic 规则校验，
        // 拒绝时按 NoService 应答（不暴露服务存在性，也不执行 handler）。
        if ( !acl.allowTopic( service ) )
        {
            Frame rep;
            rep.type    = core::MSG_RPC_REP;
            rep.corr_id = corr;
            rep.topic   = service;
            rep.payload = core::encodeRpcRep(
                static_cast<std::uint8_t>( RpcStatus::NoService ),
                std::string() );
            sendFrameTo( from_node, rep );
            return;
        }
        if ( !fn )
        {
            Frame rep;
            rep.type    = core::MSG_RPC_REP;
            rep.corr_id = corr;
            rep.topic   = service;
            rep.payload = core::encodeRpcRep(
                static_cast<std::uint8_t>( RpcStatus::NoService ),
                std::string() );
            sendFrameTo( from_node, rep );
            return;
        }
        auto task = [ this, fn, from_node, service, corr, request ]()
        {
            std::string body;
            std::uint8_t status = static_cast<std::uint8_t>( RpcStatus::Ok );
            try
            {
                body = fn( request );
            }
            catch ( ... )
            {
                status = static_cast<std::uint8_t>( RpcStatus::PeerError );
                body   = "rpc handler threw";
            }
            Frame rep;
            rep.type    = core::MSG_RPC_REP;
            rep.corr_id = corr;
            rep.topic   = service;
            rep.payload = core::encodeRpcRep( status, body );
            sendFrameTo( from_node, rep );
        };
        exec.post( rpc_lane, std::move( task ) );
    }

    // 客户端：收到应答，结算在途调用。
    void handleRpcRep( const Frame& f )
    {
        std::uint8_t status = 0;
        std::string body;
        if ( !core::parseRpcRep( f.payload, status, body ) )
        {
            return;
        }
        RpcResult r;
        // 未知数值兜底为 PeerError，避免协议版本差异写断客户端。
        switch ( static_cast<RpcStatus>( status ) )
        {
            case RpcStatus::Ok :
            case RpcStatus::Timeout :
            case RpcStatus::NoService :
            case RpcStatus::PeerError :
            case RpcStatus::TransportError :
            case RpcStatus::Cancelled :
                r.status = static_cast<RpcStatus>( status );
                break;
            default :
                r.status = RpcStatus::PeerError;
                break;
        }
        r.value = std::move( body );
        if ( rpc_disp )
        {
            rpc_disp->resolve( f.corr_id, r );
        }
    }

    void handleSvcAdvertise( const std::string& node,
                               const std::string& service )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        auto& v = rpc_remote_svcs[ service ];
        for ( auto& n : v )
        {
            if ( n == node )
            {
                return;  // 已登记
            }
        }
        v.push_back( node );
    }

    void removeNodeFromSvcs( const std::string& node )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        for ( auto& kv : rpc_remote_svcs )
        {
            auto& v = kv.second;
            v.erase( std::remove( v.begin(), v.end(), node ), v.end() );
        }
    }

    // 服务登记/注销（create/destroy RpcServer）；登记后向已连对端广播。
    void registerService( const std::string& service,
                           std::function<std::string( const std::string& )> fn )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            rpc_services[ service ] = std::move( fn );
        }
        syncRegistryTopics();  // 零配置同机自动建连：RPC 服务名注册到注册表
        if ( tcp )
        {
            for ( auto& node : tcp->connectedNodes() )
            {
                Frame a;
                a.type  = core::MSG_SVC_ADVERTISE;
                a.topic = service;
                sendFrameTo( node, a );
            }
        }
    }

    void unregisterService( const std::string& service )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            rpc_services.erase( service );
        }
        syncRegistryTopics();  // 零配置同机自动建连：RPC 服务名注销
    }

    // RPC 客户端服务名登记（通告为 sub pattern，跨机 RPC 按 key 建连）
    void registerRpcClient( const std::string& service )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            if ( !rpc_client_svcs_.insert( service ).second )
            {
                return;
            }
        }
        syncRegistryTopics();
    }

    void unregisterRpcClient( const std::string& service )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            if ( rpc_client_svcs_.erase( service ) == 0 )
            {
                return;
            }
        }
        syncRegistryTopics();
    }

    // 新连接建立后向其通告本节点全部服务（与订阅重放同理，DESIGN §13.3）。
    void replaySvcsTo( const std::string& node )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        for ( auto& kv : rpc_services )
        {
            Frame a;
            a.type  = core::MSG_SVC_ADVERTISE;
            a.topic = kv.first;
            sendFrameTo( node, a );
        }
    }

    bool findLocalHandler(
        const std::string& service,
        std::function<std::string( const std::string& )>& out )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        auto it = rpc_services.find( service );
        if ( it == rpc_services.end() )
        {
            return false;
        }
        out = it->second;
        return true;
    }

    // 选一个提供该服务的已连对端（round-robin 简化为取首个存活项）。
    bool pickServiceNode( const std::string& service, std::string& out_node )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        auto it = rpc_remote_svcs.find( service );
        if ( it == rpc_remote_svcs.end() || it->second.empty() )
        {
            return false;
        }
        out_node = it->second.front();
        return true;
    }

    // 服务当前是否可调用：本机已注册 handler，或已收到对端通告（DESIGN §8）。
    bool serviceAvailable( const std::string& service )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        if ( rpc_services.find( service ) != rpc_services.end() )
        {
            return true;
        }
        auto it = rpc_remote_svcs.find( service );
        return it != rpc_remote_svcs.end() && !it->second.empty();
    }

    RpcResult rpcCall( const std::string& service,
                        const std::string& request,
                        std::uint64_t timeout_ms )
    {
        // 本机服务：直接同步调用（无网络往返）。
        std::function<std::string( const std::string& )> fn;
        if ( findLocalHandler( service, fn ) )
        {
            try
            {
                return RpcResult { RpcStatus::Ok,
                                   fn( request ),
                                   std::string() };
            }
            catch ( ... )
            {
                return RpcResult { RpcStatus::PeerError,
                                   std::string(),
                                   "local rpc handler threw" };
            }
        }
        std::string node;
        if ( !pickServiceNode( service, node ) )
        {
            return RpcResult { RpcStatus::NoService,
                               std::string(),
                               "no service: " + service };
        }
        const std::uint32_t id       = rpc_disp->newId();
        const std::uint64_t deadline = pal::nowMs() + timeout_ms;
        auto fut = rpc_disp->registerSync( id, node, deadline );
        Frame req;
        req.type    = core::MSG_RPC_REQ;
        req.corr_id = id;
        req.topic   = service;
        req.payload = core::encodeRpcReq( ctx.uuid_hex, request );
        if ( !tcp || !tcp->sendToNode( node, core::encodeFrame( req ) ) )
        {
            rpc_disp->drop( id );
            return RpcResult { RpcStatus::TransportError,
                               std::string(),
                               "send rpc req failed" };
        }
        if ( fut.wait_for( std::chrono::milliseconds( timeout_ms ) )
             == std::future_status::timeout )
        {
            rpc_disp->drop( id );
            return RpcResult { RpcStatus::Timeout,
                               std::string(),
                               "rpc call timeout" };
        }
        return fut.get();
    }

    void rpcCallAsync( const std::string& service,
                         const std::string& request,
                         std::function<void( const RpcResult& )> cb,
                         std::uint64_t timeout_ms )
    {
        std::function<std::string( const std::string& )> fn;
        if ( findLocalHandler( service, fn ) )
        {
            exec.post(
                rpc_lane,
                [ fn, request, cb ]()
                {
                    RpcResult r { RpcStatus::Ok, std::string(), std::string() };
                    try
                    {
                        r.value = fn( request );
                    }
                    catch ( ... )
                    {
                        r.status = RpcStatus::PeerError;
                        r.error  = "local rpc handler threw";
                    }
                    if ( cb )
                    {
                        cb( r );
                    }
                } );
            return;
        }
        std::string node;
        if ( !pickServiceNode( service, node ) )
        {
            if ( cb )
            {
                cb( RpcResult { RpcStatus::NoService,
                                std::string(),
                                "no service: " + service } );
            }
            return;
        }
        const std::uint32_t id       = rpc_disp->newId();
        const std::uint64_t deadline = pal::nowMs() + timeout_ms;
        rpc_disp->registerAsync( id, node, deadline, std::move( cb ) );
        Frame req;
        req.type    = core::MSG_RPC_REQ;
        req.corr_id = id;
        req.topic   = service;
        req.payload = core::encodeRpcReq( ctx.uuid_hex, request );
        if ( !tcp || !tcp->sendToNode( node, core::encodeFrame( req ) ) )
        {
            rpc_disp->drop( id );
            if ( cb )
            {
                cb( RpcResult { RpcStatus::TransportError,
                                std::string(),
                                "send rpc req failed" } );
            }
        }
    }
};

// =============================================================================
// Publisher backend
// =============================================================================
class CorePublisherBackend final : public IPublisherBackend
{
public:
    CorePublisherBackend( CoreBackend* be,
                          std::string topic,
                          PubScope scope = PubScope::All )
        : be_( be )
        , topic_( std::move( topic ) )
        , scope_( scope )
    {
    }

    ~CorePublisherBackend() override { shutdown(); }

    bool publish( const void* data, std::size_t size ) override
    {
        if ( !be_ )
        {
            return false;
        }
        bool ok = be_->routePublish( topic_, data, size, scope_ );
        if ( ok )
        {
            published_.fetch_add( 1, std::memory_order_relaxed );
        }
        else
        {
            fails_.fetch_add( 1, std::memory_order_relaxed );
            last_fail_.store( static_cast<std::uint32_t>(
                be_->lastTransportError() ) );
        }
        return ok;
    }

    bool publish( ShmBuffer&& buffer ) override
    {
        if ( !be_ )
        {
            buffer.release();
            return false;
        }
        bool ok = false;
        if ( buffer.isShm() )
        {
            // 零拷贝描述符路径（同机多发 + 异机回退拷贝）。DESIGN §7。
            ok = be_->routePublishShm( topic_, buffer, scope_ );
            if ( ok )
            {
                shm_published_.fetch_add( 1, std::memory_order_relaxed );
            }
        }
        else
        {
            ok = be_->routePublish( topic_, buffer.data(), buffer.size(), scope_ );
        }
        buffer.release();
        if ( ok )
        {
            published_.fetch_add( 1, std::memory_order_relaxed );
        }
        else
        {
            fails_.fetch_add( 1, std::memory_order_relaxed );
            last_fail_.store(
                static_cast<std::uint32_t>( be_->lastTransportError() ) );
        }
        return ok;
    }

    void shutdown() override
    {
        if ( be_ )
        {
            be_->unregisterPublisher(
                topic_,
                scope_ );  // 同步注册表槽主题集合（同机自动建连）
            be_ = nullptr;
        }
    }

    bool allocateShm( std::size_t size,
                       ShmBuffer& out,
                       std::string* err ) override
    {
        if ( !be_ )
        {
            return false;
        }
        auto* provider = be_->shmProvider();
        if ( !provider )
        {
            if ( err )
            {
                *err = "core backend: shm plane unavailable";
            }
            return false;
        }
        out = detail::ShmBufferAccess::makeShm( *provider, size, err );
        return out.valid();
    }

    [[nodiscard]] std::size_t shmThreshold() const override
    {
        return be_ ? be_->getConfig().shm.threshold : SIZE_MAX;
    }

    [[nodiscard]] std::uint64_t publishedCount() const override
    {
        return published_.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t shmPublishedCount() const override
    {
        return shm_published_.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t allocFailures() const override
    {
        return fails_.load( std::memory_order_relaxed );
    }

    // 最近一次 publish 失败时的传输层错误码（LINK_MONITOR §4.4）
    [[nodiscard]] ErrorCode lastError() const override
    {
        return static_cast<ErrorCode>(
            last_fail_.load( std::memory_order_relaxed ) );
    }

private:
    CoreBackend* be_;
    std::string topic_;
    PubScope scope_ { PubScope::All };
    std::atomic<std::uint64_t> published_ { 0 };
    std::atomic<std::uint64_t> shm_published_ { 0 };
    std::atomic<std::uint64_t> fails_ { 0 };
    std::atomic<std::uint32_t> last_fail_ {
        static_cast<std::uint32_t>( ErrorCode::Ok )
    };
};

// =============================================================================
// Subscriber backend
// =============================================================================
class CoreSubscriberBackend final : public ISubscriberBackend
{
public:
    CoreSubscriberBackend( CoreBackend* be,
                           std::uint64_t id,
                           std::string pattern,
                           std::shared_ptr<std::atomic<std::uint64_t>> recv )
        : be_( be )
        , id_( id )
        , pattern_( std::move( pattern ) )
        , recv_( std::move( recv ) )
    {
    }

    ~CoreSubscriberBackend() override { shutdown(); }

    void shutdown() override
    {
        if ( be_ )
        {
            be_->unregisterSubscriber( id_, pattern_ );
            be_ = nullptr;
        }
    }

    [[nodiscard]] std::uint64_t receivedCount() const override
    {
        return recv_ ? recv_->load( std::memory_order_relaxed ) : 0;
    }

    [[nodiscard]] std::uint64_t shmReceivedCount() const override
    {
        return 0;
    }

    [[nodiscard]] std::uint64_t attachFailures() const override { return 0; }

    [[nodiscard]] std::uint64_t duplicateDropped() const override { return 0; }

private:
    CoreBackend* be_;
    std::uint64_t id_;
    std::string pattern_;
    std::shared_ptr<std::atomic<std::uint64_t>> recv_;
};

// =============================================================================
// RPC backends（M5，DESIGN §8）
//   server：构造登记 service→handler，析构/shutdown 注销；
//   client：call/callAsync 委派 CoreBackend 的在途派发（同步 future +
//   异步回调）。
// =============================================================================
class CoreRpcServerBackend final : public IRpcServerBackend
{
public:
    CoreRpcServerBackend(
        CoreBackend* be,
        std::string service,
        std::function<std::string( const std::string& )> handler )
        : be_( be )
        , service_( std::move( service ) )
    {
        if ( be_ )
        {
            be_->registerRpcService( service_, std::move( handler ) );
        }
    }

    ~CoreRpcServerBackend() override { shutdown(); }

    void shutdown() override
    {
        if ( be_ )
        {
            be_->unregisterRpcService( service_ );
            be_ = nullptr;
        }
    }

private:
    CoreBackend* be_;
    std::string service_;
};

class CoreRpcClientBackend final : public IRpcClientBackend
{
public:
    CoreRpcClientBackend( CoreBackend* be, std::string service )
        : be_( be )
        , service_( std::move( service ) )
    {
    }

    ~CoreRpcClientBackend() override { shutdown(); }

    void shutdown() override
    {
        if ( be_ )
        {
            be_->unregisterRpcClient(
                service_ );  // 同步通告主题（跨机 RPC 按 key 建连）
            be_ = nullptr;
        }
    }

    std::string call( const std::string& request,
                      std::uint64_t timeout_ms ) override
    {
        return be_ ? be_->rpcCall( service_, request, timeout_ms ).value
                   : std::string();
    }

    void callAsync( const std::string& request,
                     std::function<void( const std::string& )> reply,
                     std::uint64_t timeout_ms ) override
    {
        if ( !be_ )
        {
            if ( reply )
            {
                reply( std::string() );
            }
            return;
        }
        be_->rpcCallAsync(
            service_,
            request,
            [ reply ]( const RpcResult& r )
            {
                if ( reply )
                {
                    reply( r.value );
                }
            },
            timeout_ms );
    }

    RpcResult callResult( const std::string& request,
                           std::uint64_t timeout_ms ) override
    {
        if ( !be_ )
        {
            return RpcResult { RpcStatus::TransportError,
                               std::string(),
                               "backend closed" };
        }
        return be_->rpcCall( service_, request, timeout_ms );
    }

    void callAsyncResult( const std::string& request,
                            std::function<void( const RpcResult& )> reply,
                            std::uint64_t timeout_ms ) override
    {
        if ( !be_ )
        {
            if ( reply )
            {
                reply( RpcResult { RpcStatus::TransportError,
                                   std::string(),
                                   "backend closed" } );
            }
            return;
        }
        be_->rpcCallAsync(
            service_, request, std::move( reply ), timeout_ms );
    }

    bool hasService() const override
    {
        return be_ != nullptr && be_->hasService( service_ );
    }

private:
    CoreBackend* be_;
    std::string service_;
};

// =============================================================================
// CoreBackend 生命周期
// =============================================================================
CoreBackend::CoreBackend( const Config& config )
    : pimpl_( std::make_unique<Impl>( config ) )
{
}

CoreBackend::~CoreBackend()
{
    try
    {
        shutdown();
    }
    catch ( ... )
    {
    }
}

bool CoreBackend::initialize()
{
    if ( pimpl_->initialized.load() )
    {
        return true;
    }
    auto& I      = *pimpl_;
    I.started_.store( true );
    I.teardown_done_.store( false );
    I.fallback_active = I.config.registry.enabled
                        && I.config.registry.startup_policy == "fallback";
    {
        std::lock_guard<std::mutex> lk( I.error_m_ );
        I.last_error_ = {};
    }
    if ( I.config.log.has_level )
    {
        setLogLevel( I.config.log.level );
    }
    pal::setIpcDir( I.config.net.ipc_dir );
    I.ctx.init( I.config );
    I.acl.configure( I.config.acl );  // ACL 白/黑名单（DESIGN §12）
    // router 角色（DESIGN §18）：固定 relay + 控制/历史服务仅在显式开启的
    // 节点激活；普通节点默认全部闲置，行为与现状一致。
    I.is_router   = I.config.node_role.router && I.config.router.enabled;
    I.relay_active = I.is_router && I.config.relay.enabled;
    I.discovery_scope_local = I.config.discovery.scope == "local";
    if ( I.discovery_scope_local && !I.config.registry.enabled )
    {
        YYMW_CORE_LOG(
            1,
            "discovery.scope=local 依赖 registry（同机发现唯一通道），当前 "
            "registry.enabled=false → 同机/跨设备建连均不可用" );
    }
    if ( I.is_router && I.config.router.advertise )
    {
        I.ctx.caps |= core::kCapRouter | core::kCapRelay | core::kCapDirectory;
    }
    I.exec.start( 2 );

    // RPC（M5，DESIGN §8）：服务端 handler 串行 lane +
    // 客户端在途派发器（超时监控线程）。
    I.rpc_lane = I.exec.makeLane();
    I.rpc_disp = std::make_unique<core::RpcDispatcher>();
    I.rpc_disp->start();

    // QoS 调度器（生效可靠性解析；供 Router 通道选择）
    I.qos = std::make_unique<core::QosScheduler>( I.config.qos_default,
                                                  I.config.qos_topics );

    // 同机零拷贝数据面（M3）：mode != Disabled 且平台支持时启用，置 kCapShm
    // 以便建连时 HELLO 向同机对端通告能力。失败退回拷贝/TCP 路径。
    if ( I.config.shm.mode != ShmMode::Disabled )
    {
        I.shm = std::make_unique<core::ShmPlane>();
        if ( I.shm->init( I.config.shm ) )
        {
            I.ctx.caps |= core::kCapShm;
        }
        else
        {
            I.shm.reset();
        }
    }

    // BestEffort 数据报通道（UDP 单播）：绑定临时端口，收到帧走
    // Router.onData(udp)。
    if ( I.config.net.enable_udp )
    {
        I.udp = std::make_unique<core::DatagramTransport>(
            I.ctx, core::DatagramTransport::Mode::Udp );
        I.udp->setFrameSink( [ this ]( const std::string& node, Frame& f )
                               { pimpl_->onFrame( node, f, "udp" ); } );
        std::uint16_t uport = 0;
        if ( I.udp->openBind( "0.0.0.0", 0, &uport ) )
        {
            I.ctx.udp_port = uport;
        }
        else
        {
            I.udp.reset();  // 绑定失败则不启用数据报通道（数据全部走 TCP）
        }
    }

    // 同机 UDS 数据通道（DESIGN §6.2 IPC）：net.ipc_mode=="uds"（默认）时启用。
    // 必须先于 TCP 建连：HELLO 握手要通告本机 socket 路径。绑定失败 → 退回 TCP
    // 回环。Windows 无 AF_UNIX，pal 层以 UDP 回环等价实现（端点为
    // "127.0.0.1:<port>"），同机判定仍按 host_id，端点不跨机可达。
    if ( I.config.net.ipc_mode == "uds" )
    {
        I.ipc = std::make_unique<core::IpcTransport>( I.ctx );
        I.ipc->setFrameSink( [ this ]( const std::string& node, Frame& f )
                               { pimpl_->onFrame( node, f, "ipc" ); } );
        std::string bound;
        if ( I.ipc->open( I.config.net.ipc_path, &bound ) )
        {
            I.ctx.ipc_path = bound;
            I.ctx.caps |= core::kCapIpc;  // HELLO 通告 UDS 能力与端点
        }
        else
        {
            YYMW_CORE_LOG(
                1,
                "core backend: ipc bind failed, local data falls back to tcp" );
            I.ipc.reset();
        }
    }

    I.tcp = std::make_unique<core::TcpTransport>( I.ctx );
    I.tcp->setHandlers(
        [ this ]( const std::string& node, Frame& f )
        { pimpl_->onFrame( node, f, "tcp" ); },
        [ this ]( const std::string& node,
                  const std::string& name,
                  const std::string& host,
                  std::uint32_t caps,
                  const std::string& ep,
                  const std::string& remote_ip,
                  const std::string& udp_ep,
                  const std::string& ipc_ep,
                  const std::string& sys )
        {
            pimpl_->onPeerUp(
                node, name, host, caps, ep, remote_ip, udp_ep, ipc_ep, sys );
        },
        [ this ]( const std::string& node,
                  const std::string& reason,
                  ErrorCode code )
        { pimpl_->onPeerDown( node, reason, code ); } );

    // 监听端点：仅由 listen_endpoint（"tcp/ip:port"）解析
    std::string listen = stripScheme( I.config.listen_endpoint );
    if ( !listen.empty() )
    {
        std::string ip;
        std::uint16_t port = 0;
        if ( parseHostPort( listen, &ip, &port ) )
        {
            std::uint16_t actual = 0;
            if ( !I.tcp->startListen( ip, port, &actual ) )
            {
                YYMW_CORE_LOG(
                    1, "core backend: tcp listen %s failed", listen.c_str() );
            }
        }
    }
    // 零配置同机建连前提（DESIGN_OPT §3.0）：未配置任何监听端点且启用
    // registry.auto_connect → 自动监听临时端口，让同机对端可经注册表登记的
    // ctrl_port 直连本节点（数据面仍按 HELLO 协商 UDS/SHM）。
    if ( I.ctx.tcp_port == 0 && I.config.registry.enabled
         && I.config.registry.auto_connect )
    {
        std::uint16_t actual = 0;
        if ( !I.tcp->startListen( "0.0.0.0", 0, &actual ) )
        {
            YYMW_CORE_LOG( 1,
                           "core backend: auto listen failed, same-host auto "
                           "connect limited" );
        }
    }

    I.router =
        std::make_unique<core::Router>( I.ctx, I.reg, I.dedup, I.exec, *I.tcp );
    // 启用 BestEffort 数据报次级通道（若 udp 可用）
    I.router->setBesteffortChannel( I.udp.get(), I.qos.get() );
    // 启用同机 UDS 数据通道（若可用）：同机对端 DATA 帧优先走 UDS
    if ( I.ipc )
    {
        I.router->setLocalChannel(
            I.ipc.get(),
            [ this ]( const std::string& node )
            { return pimpl_->ipcReadyFor( node ); } );
    }

    // router 数据接收入钩子：固定 relay 扇出 + 历史回看写入（DESIGN §18.3/
    // §18.4）。非 router 节点不设置，onData 行为与现状一致。
    // 历史镜像订阅：按 history.patterns 登记本机订阅（handler=null 不投递
    // 业务，仅驱动 SUB/beacon 通告让上游多送一份备份数据，代价显式可控）。
    if ( I.is_router && !I.config.history.patterns.empty() )
    {
        I.history = std::make_unique<core::HistoryStore>( I.config.history );
        for ( auto& pat : I.config.history.patterns )
        {
            if ( !I.acl.allowTopic( pat ) )
            {
                continue;  // ACL 拒绝的 pattern 不订阅
            }
            core::TopicMatcher m;
            m.compile( pat );
            I.hist_matchers_.push_back( m );
            SubInfo q;
            q.pattern     = pat;
            q.reliability = 1;  // 备份走可靠通道（TCP）
            I.reg.addLocal( pat, q, nullptr, I.exec.makeLane() );
        }
    }
    if ( I.is_router && ( I.relay_active || I.history ) )
    {
        I.router->setIngestHook(
            [ this ]( const std::string& from_node,
                      const std::string& src,
                      const core::Frame& f,
                      const std::string& body )
            {
                pimpl_->onIngestData( from_node, src, f, body );
            } );
    }

    // 静态连接目标：connect_endpoint（对端 publish/listen 端点）。
    // persistent=true：持久重连目标——对端崩溃重启后自动重拨恢复（DESIGN
    // §6.2）。
    std::string conn = stripScheme( I.config.connect_endpoint );
    if ( !conn.empty() )
    {
        std::string host;
        std::uint16_t port = 0;
        if ( parseHostPort( conn, &host, &port ) && port > 0 )
        {
            I.tcp->connect( host, port, true );
        }
    }

    // router 静态互联（DESIGN §18.7）：router.peers 持久重连拨号，router 链
    // 的唯一跨设备通道（scope=local 下不依赖 beacon 发现）。对端重启经
    // persistent 语义自动恢复；SUB/DATA 沿链传播由 relay 聚合机制自组织。
    if ( I.is_router )
    {
        for ( auto& ep : I.config.router.peers )
        {
            std::string host;
            std::uint16_t port = 0;
            if ( parseHostPort( stripScheme( ep ), &host, &port ) && port > 0 )
            {
                I.tcp->connect( host, port, true );
            }
            else
            {
                YYMW_CORE_LOG( 1,
                               "router.peers 非法端点 '%s'（期望 ip:port），"
                               "已忽略",
                               ep.c_str() );
            }
        }
    }

    // 链路监控（DESIGN LINK_MONITOR §4.2/§4.5）：内部周期探测网卡链路。
    // 拔线 → 秒级上报 link_down + 暂停拨号；插回 → 重触发启动握手自动恢复。
    if ( I.config.net.link_monitor.enabled )
    {
        I.netmon = std::make_unique<NetworkInformation>();
        I.netmon->setCallback(
            [ this ]( Reachability r, const NetworkStatus& s )
            { pimpl_->onLinkState( r, s ); } );
        I.netmon->start( I.config.net.link_monitor.interval_ms );
    }

#if !defined( __ANDROID__ )
    {
        const char* env = std::getenv( "YYMW_REGISTRY_DIR" );
        if ( !I.config.registry.segment_dir.empty()
             || ( env != nullptr && env[ 0 ] != '\0' ) )
        {
            static std::once_flag warn_once;
            std::call_once(
                warn_once,
                []()
                {
#if defined( _WIN32 )
                    YYMW_CORE_LOG(
                        1,
                        "registry.segment_dir/YYMW_REGISTRY_DIR 在 Windows 由"
                        "命名映射实现，目录配置不生效（非普通目录权限问题）" );
#else
                    YYMW_CORE_LOG(
                        1,
                        "registry.segment_dir/YYMW_REGISTRY_DIR 在非 Android "
                        "POSIX 平台对注册表不生效，实际对象为 /dev/shm/"
                        "<segment_name>" );
#endif
                } );
        }
    }
#endif

    // 本机全局注册表（M4，DESIGN §9.2）：登记本节点 + 心跳 + 异常回收。全系统
    // 唯一段（同机进程按 config.registry.segment_name 共享）。首次同步尝试；
    // 打开失败不再终局降级——autoconn 守护线程按退避策略重试并在成功后补登记。
    if ( I.config.registry.enabled )
    {
        const bool reg_ok = I.ensureRegistry();
        if ( !reg_ok && I.config.registry.startup_policy == "strict" )
        {
            {
                std::lock_guard<std::mutex> lk( I.error_m_ );
                I.last_error_ = I.registry_failure_;
                if ( I.last_error_.ok() )
                {
                    I.last_error_ = { ErrorCode::RegistryUnavailable,
                                      "registry open failed" };
                }
            }
            YYMW_CORE_LOG( 0,
                           "registry: startup_policy=strict 注册表打开失败，"
                           "中止初始化并有序回滚" );
            shutdown();
            return false;
        }
        if ( I.fallback_active )
        {
            I.ldb = std::make_unique<core::LoopbackDirectory>();
            core::LoopbackDirectory::Options lo;
            lo.segment_name         = I.config.registry.segment_name;
            lo.transport            = I.config.registry.fallback.transport;
            lo.bootstrap_port       = I.config.registry.fallback.bootstrap_port;
            lo.bootstrap_port_base  = I.config.registry.fallback.bootstrap_port_base;
            lo.bootstrap_port_range = I.config.registry.fallback.bootstrap_port_range;
            lo.token                = I.config.registry.fallback.token;
            lo.heartbeat_ms         = I.config.registry.heartbeat_ms;
            lo.dead_ms              = I.config.registry.dead_ms;
            core::LoopbackDirectory::Self ls;
            ls.node_id   = I.ctx.uuid_hex;
            ls.name      = I.ctx.name;
            ls.host_id   = I.ctx.host_id;
            ls.system_id = I.ctx.system_id;
            ls.pid       = I.ctx.pid;
            ls.caps      = I.ctx.caps;
            ls.ctrl_port = I.ctx.tcp_port;
            if ( !I.ldb->start( lo, ls ) )
            {
                YYMW_CORE_LOG( 0,
                               "registry: fallback 引导目录启动失败：%s",
                               I.ldb->reason().c_str() );
                I.ldb.reset();
            }
            else
            {
                I.syncRegistryTopics();
            }
        }
    }

    // 守护/扫描线程：registry 启用即启动（auto_connect=false 时仅做打开失败
    // 退避守护，不扫描）；线程内重试成功后会自行补登记主题并恢复扫描。
    if ( I.config.registry.enabled
         && ( I.config.registry.auto_connect
              || I.config.registry.retry_initial_ms > 0 ) )
    {
        I.autoconn_stop_.store( false );
        I.autoconn_th_ = std::thread( &Impl::autoconnLoop, &I );
    }

    // router 控制面/历史查询服务（DESIGN §18.5）：随 rpc_services 登记，
    // beacon pubs 与 SVC_ADVERTISE 自动通告；ACL 在 handleRpcReq 生效点 5
    // 校验 service 名（量产建议 allow_topics 仅放本机网段可达的管理节点）。
    if ( I.is_router && I.config.router.control_services )
    {
        I.registerRouterServices();
    }
    if ( I.is_router )
    {
        I.syncRegistryTopics();  // 把 router 能力/服务纳入 beacon 通告
    }

    I.initialized.store( true );
    return true;
}

void CoreBackend::shutdown()
{
    if ( !pimpl_->started_.load()
         || pimpl_->teardown_done_.exchange( true ) )
    {
        return;
    }
    pimpl_->initialized.store( false );
    auto& I = *pimpl_;
    // 优雅退出（§3.0.1 要点 6）：向已连接对端发 MSG_BYE，对端据此优雅清理
    if ( I.tcp )
    {
        core::Frame bye;
        bye.type                = core::MSG_BYE;
        const std::string bytes = core::encodeFrame( bye );
        for ( auto& node : I.tcp->connectedNodes() )
        {
            I.tcp->sendToNode( node, bytes );
        }
    }
    // 严格有序（§4.1）：停链路监控→停发现→注销注册表项→关传输。先停链路
    // 监控与 beacon/心跳线程，避免其回调在传输拆除后访问已释放组件。
    if ( I.netmon )
    {
        I.netmon->stop();
        I.netmon.reset();
    }
    I.discovery.reset();  // ~DiscoveryManager 发 leave beacon 并 join 线程
    // 停 leave 待判死扫描（发现已停，不会再产生新的待判死项）。
    I.leave_stop_.store( true );
    if ( I.leave_th_.joinable() )
    {
        I.leave_th_.join();
        I.leave_th_ = {};
    }
    {
        std::lock_guard<std::mutex> lk( I.leave_m );
        I.pending_leave_.clear();
        I.leave_started_ = false;
    }
    I.autoconn_stop_.store(
        true );  // 先停同机自动建连扫描（避免访问已注销的注册表）
    if ( I.autoconn_th_.joinable() )
    {
        I.autoconn_th_.join();
        I.autoconn_th_ = {};
    }
    // 停 fallback 引导目录（先于业务 TCP 传输停止，避免目录线程使用已清理
    // 状态）；stop() 会 shutdown 活动 fd 唤醒阻塞收包并 join。
    if ( I.ldb )
    {
        I.ldb->stop();
        I.ldb.reset();
    }
    // 先在 registry_m_ 内把 unique_ptr 所有权移出（与业务线程的加锁访问
    // 互斥），再在锁外析构：close() 会 join 心跳线程，而心跳线程的主题重放
    // 回调要取 registry_m_，持锁 reset 会自死锁。
    std::unique_ptr<core::ShmGlobalRegistry> dead_registry;
    {
        std::lock_guard<std::mutex> lk( I.registry_m_ );
        dead_registry = std::move( I.registry );
    }
    dead_registry.reset();  // 注销本节点槽位，停心跳/回收线程
    if ( I.tcp )
    {
        I.tcp->shutdown();  // 停数据面：join reader 线程，停止回调触发（DESIGN
                            // §4.1）
    }
    if ( I.udp )
    {
        I.udp->shutdown();  // 停数据报接收线程
    }
    if ( I.ipc )
    {
        I.ipc->shutdown();  // 停 UDS 接收线程并清理 socket 文件
    }
    I.exec.stop();  // 再停回调池
    // 停 RPC 客户端派发（数据面已关，不会再有应答；余量按 TransportError
    // 结算）。
    if ( I.rpc_disp )
    {
        I.rpc_disp->stop();
        I.rpc_disp.reset();
    }
    I.router.reset();
    if ( I.tcp )
    {
        I.tcp.reset();
    }
    if ( I.udp )
    {
        I.udp.reset();
    }
    if ( I.ipc )
    {
        I.ipc.reset();
    }
    if ( I.qos )
    {
        I.qos->shutdown();
        I.qos.reset();
    }
    if ( I.shm )
    {
        I.shm->shutdown();  // 最后释放共享内存数据面（DESIGN §4.1）
        I.shm.reset();
    }
    if ( I.history )
    {
        I.history.reset();
    }
    I.hist_matchers_.clear();
    I.reg.clearAll();
    {
        std::lock_guard<std::mutex> lk( I.peers_m );
        I.peers.clear();
    }
    {
        std::lock_guard<std::mutex> lk( I.bye_m );
        I.bye_nodes_.clear();
    }
    {
        std::lock_guard<std::mutex> lk( I.ann_m );
        I.ann_seen_.clear();
    }
    {
        std::lock_guard<std::mutex> lk( I.rt_m );
        I.router_nodes_.clear();
    }
    {
        std::lock_guard<std::mutex> lk( I.rpc_m );
        I.rpc_services.clear();
        I.rpc_remote_svcs.clear();
        I.rpc_client_svcs_.clear();
    }
    {
        std::lock_guard<std::mutex> lk( I.disc_m );
        I.disc_meta.clear();
    }
    I.discovery_enabled.store( false );
    I.registry_retry_delay_ms_ = 0;
    I.registry_next_retry_ms_  = 0;
    I.last_transport_error_.store(
        static_cast<std::uint32_t>( ErrorCode::Ok ) );
    I.started_.store( false );
}

bool CoreBackend::isInitialized() const
{
    return pimpl_->initialized.load();
}

ErrorInfo CoreBackend::lastError() const
{
    std::lock_guard<std::mutex> lk( pimpl_->error_m_ );
    return pimpl_->last_error_;
}

const Config& CoreBackend::getConfig() const
{
    return pimpl_->config;
}

const char* CoreBackend::backendName() const
{
    return "core";
}

ShmMode CoreBackend::effectiveShmMode() const
{
    return pimpl_->shm ? ShmMode::External : ShmMode::Disabled;
}

yyshm::ShmCapability CoreBackend::shmCapability() const
{
    return yyshm::ShmCapability {};
}

yyshm::Provider* CoreBackend::shmProvider()
{
    return pimpl_->shm ? pimpl_->shm->provider() : nullptr;
}

std::unique_ptr<IPublisherBackend> CoreBackend::createPublisher(
    const std::string& topic )
{
    return createPublisher( topic, PubScope::All );
}

std::unique_ptr<IPublisherBackend> CoreBackend::createPublisher(
    const std::string& topic,
    PubScope scope )
{
    // fail fast 校验点（当前无全局形态与 Remote 位冲突：discovery.scope=
    // "local" 形态下跨设备数据仍可经 router 链投递，Remote 位合法。后续若
    // 增加"完全无跨设备路径"的全局形态，在此追加判定并返回 nullptr）。
    // 登记本机发布表并同步注册表槽（同机零配置 topic 自动建连数据源，
    // DESIGN_OPT §3.0）；Host/Remote 位拆分通告——注册表槽只见 Host 位，
    // beacon 只见 Remote 位（PubScope 契约）。
    pimpl_->reg.addLocalPub( topic, scope );
    pimpl_->syncRegistryTopics();
    return std::make_unique<CorePublisherBackend>( this, topic, scope );
}

void CoreBackend::unregisterPublisher( const std::string& topic,
                                        PubScope scope )
{
    if ( !pimpl_->initialized.load() )
    {
        return;  // backend shutdown 后 no-op
    }
    pimpl_->reg.removeLocalPub( topic, scope );
    pimpl_->syncRegistryTopics();
}

std::unique_ptr<ISubscriberBackend> CoreBackend::createSubscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler )
{
    return createSubscriber( topic, std::move( handler ), std::string() );
}

std::unique_ptr<ISubscriberBackend> CoreBackend::createSubscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler,
    const std::string& connect_endpoint )
{
    // 订阅层 ACL（DESIGN §12 生效点 3）：本机订阅 pattern 命中 deny/allow
    // 规则 → 拒绝创建（mw 层返回 nullptr）。
    if ( !pimpl_->acl.allowTopic( topic ) )
    {
        YYMW_CORE_LOG( 1, "acl: local subscribe '%s' denied", topic.c_str() );
        return nullptr;
    }
    // 定向订阅：若给出对端端点，确保已建立到该端点的 TCP 连接（持久重连目标）
    if ( !connect_endpoint.empty() && pimpl_->tcp )
    {
        std::string host;
        std::uint16_t port = 0;
        if ( parseHostPort( stripScheme( connect_endpoint ), &host, &port )
             && port > 0 )
        {
            pimpl_->tcp->connect( host, port, true );
        }
    }

    auto recv        = std::make_shared<std::atomic<std::uint64_t>>( 0 );
    auto user        = std::move( handler );
    std::uint64_t id = registerSubscriber(
        topic,
        1,
        core::kTransTcp,
        5,
        0,
        [ recv, user ]( const Message& m )
        {
            recv->fetch_add( 1, std::memory_order_relaxed );
            if ( user )
            {
                user( m );
            }
        } );
    return std::make_unique<CoreSubscriberBackend>( this, id, topic, recv );
}

std::unique_ptr<ISubscriberBackend> CoreBackend::createRemoteSubscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler )
{
    // 订阅层 ACL 与普通订阅一致；免检仅针对本进程 LocalBus 路径。
    if ( !pimpl_->acl.allowTopic( topic ) )
    {
        YYMW_CORE_LOG( 1,
                       "acl: local remote-subscribe '%s' denied",
                       topic.c_str() );
        return nullptr;
    }
    auto recv        = std::make_shared<std::atomic<std::uint64_t>>( 0 );
    auto user        = std::move( handler );
    std::uint64_t id = registerSubscriber(
        topic,
        1,
        core::kTransTcp,
        5,
        0,
        [ recv, user ]( const Message& m )
        {
            recv->fetch_add( 1, std::memory_order_relaxed );
            if ( user )
            {
                user( m );
            }
        },
        true );
    return std::make_unique<CoreSubscriberBackend>( this, id, topic, recv );
}

ByteInterest CoreBackend::byteInterest( const std::string& topic )
{
    ByteInterest out;
    // 1) 本机字节订阅（排除 remote-only 代理）
    auto locals = pimpl_->reg.matchLocal( topic );
    for ( const auto& sub : locals )
    {
        if ( sub && !sub->remote_only )
        {
            out.local_byte = true;
            break;
        }
    }
    // 2) 远端订阅者按对端能力拆分：同机 SHM / 同机拷贝 / 跨 host
    auto peers = pimpl_->reg.peersMatching( topic );
    if ( !peers.empty() )
    {
        std::lock_guard<std::mutex> lk( pimpl_->peers_m );
        for ( const auto& node_id : peers )
        {
            auto it = pimpl_->peers.find( node_id );
            if ( it == pimpl_->peers.end() )
            {
                ++out.remote_peers;
                continue;
            }
            const auto& pr = it->second;
            if ( ( pr.caps & core::kCapRouter ) != 0 )
            {
                out.relay_downstream = true;
            }
            if ( pr.host_id == pimpl_->ctx.host_id )
            {
                if ( ( pr.caps & core::kCapShm ) != 0 )
                {
                    ++out.same_host_shm_peers;
                }
                else
                {
                    ++out.same_host_copy_peers;
                }
            }
            else
            {
                ++out.remote_peers;
            }
        }
    }
    return out;
}

Message CoreBackend::shareShm( const ShmBuffer& buffer )
{
    if ( !pimpl_->shm || !pimpl_->shm->enabled() )
    {
        return Message::makeInvalid();
    }
    yyshm::Descriptor desc {};
    void* data         = nullptr;
    std::size_t length = 0;
    if ( !detail::ShmBufferAccess::inspect( buffer, &desc, &data, &length )
         || length == 0 )
    {
        return Message::makeInvalid();
    }
    auto seg = pimpl_->shm->attach( desc );
    if ( !seg )
    {
        return Message::makeInvalid();
    }
    return Message::makeShm( std::move( seg ),
                             0,
                             length,
                             std::string(),
                             0,
                             std::string(),
                             std::string(),
                             "shm",
                             0 );
}

std::unique_ptr<IRpcServerBackend> CoreBackend::createRpcServer(
    const std::string& service,
    std::function<std::string( const std::string& )> handler )
{
    // RPC ACL（DESIGN §12 生效点 5）：service 名按 topic 规则校验。
    if ( !pimpl_->acl.allowTopic( service ) )
    {
        YYMW_CORE_LOG( 1, "acl: rpc service '%s' denied", service.c_str() );
        return nullptr;
    }
    return std::make_unique<CoreRpcServerBackend>(
        this, service, std::move( handler ) );
}

std::unique_ptr<IRpcClientBackend> CoreBackend::createRpcClient(
    const std::string& service )
{
    pimpl_->registerRpcClient(
        service );  // 通告为 sub pattern（跨机 RPC 按 key 建连）
    return std::make_unique<CoreRpcClientBackend>( this, service );
}

void CoreBackend::registerRpcClient( const std::string& service )
{
    {
        std::lock_guard<std::mutex> lk( pimpl_->rpc_m );
        if ( !pimpl_->rpc_client_svcs_.insert( service ).second )
        {
            return;
        }
    }
    pimpl_->syncRegistryTopics();
}

void CoreBackend::unregisterRpcClient( const std::string& service )
{
    {
        std::lock_guard<std::mutex> lk( pimpl_->rpc_m );
        if ( pimpl_->rpc_client_svcs_.erase( service ) == 0 )
        {
            return;
        }
    }
    if ( !pimpl_->initialized.load() )
    {
        return;  // backend shutdown 后 no-op
    }
    pimpl_->syncRegistryTopics();
}

// ---- RPC 内部接口委派（backend 类经此访问 Impl，DESIGN §8）----
void CoreBackend::registerRpcService(
    const std::string& service,
    std::function<std::string( const std::string& )> fn )
{
    pimpl_->registerService( service, std::move( fn ) );
}

void CoreBackend::unregisterRpcService( const std::string& service )
{
    if ( !pimpl_->initialized.load() )
    {
        return;  // shutdown 后 no-op
    }
    pimpl_->unregisterService( service );
}

RpcResult CoreBackend::rpcCall( const std::string& service,
                                 const std::string& request,
                                 std::uint64_t timeout_ms )
{
    if ( !pimpl_->initialized.load() || !pimpl_->rpc_disp )
    {
        return RpcResult { RpcStatus::TransportError,
                           std::string(),
                           "backend not initialized" };
    }
    return pimpl_->rpcCall( service, request, timeout_ms );
}

void CoreBackend::rpcCallAsync( const std::string& service,
                                  const std::string& request,
                                  std::function<void( const RpcResult& )> cb,
                                  std::uint64_t timeout_ms )
{
    if ( !pimpl_->initialized.load() || !pimpl_->rpc_disp )
    {
        if ( cb )
        {
            cb( RpcResult { RpcStatus::TransportError,
                            std::string(),
                            "backend not initialized" } );
        }
        return;
    }
    pimpl_->rpcCallAsync( service, request, std::move( cb ), timeout_ms );
}

bool CoreBackend::enableDiscovery( const std::string& metadata,
                                    PeerAliveHandler on_alive,
                                    PeerDeadHandler on_dead )
{
    {
        std::lock_guard<std::mutex> lk( pimpl_->disc_m );
        pimpl_->discovery_metadata = metadata;
        pimpl_->on_alive           = std::move( on_alive );
        pimpl_->on_dead            = std::move( on_dead );
    }
    pimpl_->discovery_enabled.store( true );

    // discovery.scope="local"（DESIGN §9.5）：不启动网络 beacon，仅保留
    // 上/下线回调（TCP/注册表事件仍触发）。同机建连走注册表 auto_connect，
    // 跨设备只经 router 静态互联（router.peers）。
    if ( pimpl_->discovery_scope_local )
    {
        bool reg_active = false;
        {
            std::lock_guard<std::mutex> lk( pimpl_->registry_m_ );
            reg_active =
                ( pimpl_->registry && pimpl_->registry->active() );
        }
        if ( !reg_active )
        {
            YYMW_CORE_LOG( 0,
                           "discovery.scope=local：registry 当前不可用且未启动网络 "
                           "beacon → 同机自动建连暂时暂停；若已启用退避重试，"
                           "registry 恢复后将自动补登记并重连" );
        }
        return true;
    }

    // 启动 beacon 发现（M4，DESIGN §9.1）：组播 + 静态单播兜底，租约淘汰。
    // 已启动或平台不支持 socket → 仅保留回调（TCP 静态连接仍可触发上/下线）。
    if ( !pimpl_->discovery )
    {
        const auto& d = pimpl_->config.discovery;
        core::DiscoveryOptions opt;
        opt.enabled     = true;  // scope=local 已提前返回；其余作用域启动 beacon
        opt.mcast_group = d.mcast_group;
        opt.mcast_port  = d.mcast_port;
        opt.beacon_ms   = d.beacon_ms;
        opt.lease_ms    = d.lease_ms;
        if ( !pimpl_->config.net.interfaces.empty() )
        {
            opt.iface = pimpl_->config.net.interfaces.front();
        }
        opt.unicast_peers = d.unicast_peers;
        pimpl_->discovery =
            std::make_unique<core::DiscoveryManager>( pimpl_->ctx );
        pimpl_->discovery->setSelfMetadata( metadata );
        pimpl_->discovery->setCallbacks(
            [ this ]( const core::DiscoveredNode& n )
            {
                // 发现层 ACL（DESIGN §12 生效点 1）：被 deny 的节点收到 beacon
                // 直接忽略（不登记、不建连）。建连由 on_announce 按 key
                // 匹配驱动。
                if ( !pimpl_->acl.allowPeer( n.name, n.ctrl_ip ) )
                {
                    YYMW_CORE_LOG( 1,
                                   "acl: discovery beacon from %s(%s) denied",
                                   n.name.c_str(),
                                   n.ctrl_ip.c_str() );
                    return;
                }
                {
                    std::lock_guard<std::mutex> lk( pimpl_->disc_m );
                    pimpl_->disc_meta[ n.uuid_hex ] = n.metadata;
                }
            },
            [ this ]( const std::string& uuid, const std::string& reason )
            {
                // router beacon 静默/leave：先退出可见集，必要时触发
                // direct_fallback 重放（DESIGN §18.2）。
                pimpl_->forgetRouter( uuid );
                // leave beacon 与 TCP BYE/FIN 语义重复：TCP 仍连接时以 BYE/FIN
                // 为准 （保证 reason="bye" 可确定性上报）；beacon-only 对端仍由
                // leave 清理。但 leave 已把节点移出租约表，不会再有
                // lease_timeout → 记为待判死，租约到期仍无新 beacon 时补报。
                if ( reason == "leave" && pimpl_->tcp
                     && pimpl_->tcp->isNodeConnected( uuid ) )
                {
                    pimpl_->deferLeave( uuid );
                    return;
                }
                pimpl_->onPeerDown(
                    uuid,
                    reason,
                    reason == "lease_timeout" ? ErrorCode::DiscoveryLeaseExpired
                                              : ErrorCode::DiscoveryPeerNotFound );
            },
            [ this ]( const core::DiscoveredNode& n )
            {
                // 无状态匹配建连（DESIGN_OPT §3.0.1）：每拍通告即评估
                pimpl_->noteBeacon( n.uuid_hex );
                pimpl_->onDiscoveryAnnounce( n );
            } );
        pimpl_->discovery->start( opt );
        // discovery 已启动 → 把本机主题喂给 beacon（含即时补发一拍）
        pimpl_->syncRegistryTopics();
    }
    return true;
}

bool CoreBackend::updateDiscoveryMetadata( const std::string& metadata )
{
    std::lock_guard<std::mutex> lk( pimpl_->disc_m );
    pimpl_->discovery_metadata = metadata;
    if ( pimpl_->discovery )
    {
        pimpl_->discovery->setSelfMetadata( metadata );
    }
    return true;
}

void CoreBackend::disableDiscovery()
{
    pimpl_->discovery_enabled.store( false );
    if ( pimpl_->discovery )
    {
        pimpl_->discovery->stop();
        pimpl_->discovery.reset();
    }
    std::lock_guard<std::mutex> lk( pimpl_->disc_m );
    pimpl_->on_alive = nullptr;
    pimpl_->on_dead  = nullptr;
    pimpl_->disc_meta.clear();
    // 本节点已退出发现域：不再补报对端 leave（避免停发现后仍拆对端）。
    {
        std::lock_guard<std::mutex> lk( pimpl_->leave_m );
        pimpl_->pending_leave_.clear();
    }
}

bool CoreBackend::setPeerEventCallback( PeerEventCallback cb )
{
    std::lock_guard<std::mutex> lk( pimpl_->pev_m );
    pimpl_->on_peer_event = std::move( cb );
    return true;
}

ErrorCode CoreBackend::lastTransportError() const
{
    return static_cast<ErrorCode>(
        pimpl_->last_transport_error_.load( std::memory_order_relaxed ) );
}

bool CoreBackend::flush( int timeout_ms )
{
    // 排空各对端有界发送队列（QoS 写线程异步发出）：轮询直至无待发或超时。
    // timeout_ms<0 视为无限等待上限（封顶 5s）。
    auto& I = *pimpl_;
    if ( !I.qos )
    {
        return true;
    }
    std::uint64_t budget =
        ( timeout_ms < 0 ? 5000u : static_cast<std::uint32_t>( timeout_ms ) );
    const std::uint64_t start = pal::nowMs();
    while ( I.qos->pendingTotal() > 0 )
    {
        if ( pal::nowMs() - start >= budget )
        {
            return I.qos->pendingTotal() == 0;
        }
        pal::sleepMs( 2 );
    }
    return true;
}

NodeStats CoreBackend::stats() const
{
    NodeStats s;
    s.node_id = pimpl_->ctx.uuid_hex;
    s.host_id = pimpl_->ctx.host_id;
    if ( pimpl_->tcp )
    {
        s.tcp_sent = pimpl_->tcp->sentFrames();
        s.tcp_recv = pimpl_->tcp->recvFrames();
    }
    if ( pimpl_->udp )
    {
        s.udp_sent = pimpl_->udp->sentFrames();
        s.udp_recv = pimpl_->udp->recvFrames();
    }
    if ( pimpl_->ipc )
    {
        s.ipc_sent = pimpl_->ipc->sentFrames();
        s.ipc_recv = pimpl_->ipc->recvFrames();
    }
    if ( pimpl_->shm )
    {
        s.shm_published = pimpl_->shm->published();
        s.shm_received  = pimpl_->shm->received();
    }
    if ( pimpl_->router )
    {
        s.net_dropped = pimpl_->router->dupDropped();
    }
    // QoS 队列丢帧（深度/截止/寿命/无对端）计入网络丢帧总数（DESIGN §13）。
    if ( pimpl_->qos )
    {
        auto qs = pimpl_->qos->snapshotStats();
        s.net_dropped += qs.dropped_depth + qs.dropped_deadline
                         + qs.dropped_lifespan + qs.dropped_no_peer + qs.failed;
    }
    s.peers_connected = static_cast<std::uint64_t>( pimpl_->peerCount() );
    // router/relay/历史回看指标（DESIGN §18；非 router 节点恒为 0）
    s.relay_fanout_sent = pimpl_->relay_fanout_sent_.load();
    s.relay_fanout_dropped = pimpl_->relay_fanout_dropped_.load();
    s.relay_shm_alloc_fail = pimpl_->relay_shm_alloc_fail_.load();
    s.relay_direct_fallback = pimpl_->relay_direct_fallback_.load();
    if ( pimpl_->history )
    {
        auto* h = pimpl_->history.get();
        s.history_evicted       = h->evicted();
        s.history_evicted_bytes = h->evictedBytes();
        std::uint64_t live      = 0;
        for ( auto& b : h->backlog( std::string() ) )
        {
            live += b.count;
        }
        s.history_stored = live + h->evicted();
    }
    // 主题级指标（DESIGN §3.3）：Router 聚合的逐主题 published/received/
    // dropped/dedup_dropped。reassemble_timeouts 在订阅端重组器内（mw 层），
    // 经 Subscriber::chunkedDroppedFrames() 查询，此处不重复计数。
    if ( pimpl_->router )
    {
        s.topics = pimpl_->router->topicStats();
    }
    // 全局注册表健康度（修复/重试可观测，fix_plan §5.3）
    {
        std::lock_guard<std::mutex> lk( pimpl_->registry_m_ );
        if ( pimpl_->registry )
        {
            s.registry_active   = pimpl_->registry->active();
            s.registry_path     = pimpl_->registry->path();
            s.registry_error    = pimpl_->registry->lastError();
            s.registry_repairs  = pimpl_->registry->repairCount();
            s.registry_reclaims = pimpl_->registry->reclaimCount();
        }
        s.registry_reopens = pimpl_->registry_reopens_;
    }
    std::string saved_path;
    std::string saved_err;
    {
        std::lock_guard<std::mutex> lk( pimpl_->error_m_ );
        saved_path = pimpl_->registry_last_path_;
        saved_err  = pimpl_->registry_last_error_;
    }
    if ( s.registry_path.empty() )
    {
        s.registry_path = saved_path;
    }
    if ( s.registry_error.empty() )
    {
        s.registry_error = saved_err;
    }
    if ( !pimpl_->config.registry.enabled )
    {
        s.registry_mode = "disabled";
    }
    else if ( s.registry_active )
    {
        s.registry_mode = "shm";
    }
    else if ( pimpl_->ldb && pimpl_->ldb->ready() )
    {
        s.registry_mode = "loopback_directory";
    }
    else
    {
        s.registry_mode = "shm";
    }
    if ( pimpl_->ldb )
    {
        s.bootstrap_role       = pimpl_->ldb->role();
        s.bootstrap_endpoint   = pimpl_->ldb->endpoint();
        s.bootstrap_generation = pimpl_->ldb->generation();
        s.fallback_reason      = pimpl_->ldb->reason();
    }
    else
    {
        s.bootstrap_role = "none";
    }
    if ( s.fallback_reason.empty() && !saved_err.empty() )
    {
        s.fallback_reason = saved_err;
    }
    return s;
}

std::vector<LocalNodeInfo> CoreBackend::localNodes() const
{
    std::vector<LocalNodeInfo> out;
    std::unordered_map<std::string, std::size_t> index;
    {
        std::lock_guard<std::mutex> lk( pimpl_->peers_m );
        out.reserve( pimpl_->peers.size() );
        for ( auto& kv : pimpl_->peers )
        {
            LocalNodeInfo n;
            n.node_id          = kv.second.node_id;
            n.host_id          = kv.second.host_id;
            n.has_shm          = ( kv.second.caps & core::kCapShm ) != 0;
            index[ n.node_id ] = out.size();
            out.push_back( std::move( n ) );
        }
    }
    // 合并本机全局注册表（M4）：补充尚未建连的同机节点，并回填 name/pid/心跳。
    std::vector<LocalNodeInfo> reg_nodes;
    {
        std::lock_guard<std::mutex> lk( pimpl_->registry_m_ );
        if ( pimpl_->registry && pimpl_->registry->active() )
        {
            reg_nodes = pimpl_->registry->listAlive();
        }
    }
    {
        for ( auto& rn : reg_nodes )
        {
            auto it = index.find( rn.node_id );
            if ( it == index.end() )
            {
                index[ rn.node_id ] = out.size();
                out.push_back( std::move( rn ) );
            }
            else
            {
                auto& dst = out[ it->second ];
                if ( dst.name.empty() )
                {
                    dst.name = rn.name;
                }
                if ( dst.pid == 0 )
                {
                    dst.pid = rn.pid;
                }
                if ( dst.last_heartbeat_ms == 0 )
                {
                    dst.last_heartbeat_ms = rn.last_heartbeat_ms;
                }
                dst.has_shm = dst.has_shm || rn.has_shm;
            }
        }
    }
    // 合并 fallback 目录成员：补充注册表不可用/分裂时尚未出现的同机节点
    if ( pimpl_->ldb && pimpl_->ldb->ready() )
    {
        auto dir_nodes = pimpl_->ldb->snapshot();
        for ( auto& dn : dir_nodes )
        {
            if ( dn.node_id.empty() )
            {
                continue;
            }
            auto it = index.find( dn.node_id );
            if ( it == index.end() )
            {
                index[ dn.node_id ] = out.size();
                out.push_back( std::move( dn ) );
            }
            else
            {
                auto& dst = out[ it->second ];
                if ( dst.name.empty() )
                {
                    dst.name = dn.name;
                }
                if ( dst.pid == 0 )
                {
                    dst.pid = dn.pid;
                }
                if ( dst.host_id.empty() )
                {
                    dst.host_id = dn.host_id;
                }
                if ( dst.ctrl_port == 0 )
                {
                    dst.ctrl_port = dn.ctrl_port;
                }
                if ( dst.caps == 0 )
                {
                    dst.caps = dn.caps;
                }
                if ( dst.last_heartbeat_ms == 0 )
                {
                    dst.last_heartbeat_ms = dn.last_heartbeat_ms;
                }
                dst.has_shm = dst.has_shm || dn.has_shm;
            }
        }
    }
    return out;
}

// ---- 内部接口 ----
bool CoreBackend::routePublish( const std::string& topic,
                                 const void* data,
                                 std::size_t size,
                                 PubScope scope )
{
    if ( !pimpl_->router )
    {
        return false;
    }
    // 发布层 ACL（DESIGN §12 生效点 4）：本机发布前校验 topic 允许发布。
    if ( !pimpl_->acl.allowTopic( topic ) )
    {
        YYMW_CORE_LOG( 1, "acl: publish to '%s' denied", topic.c_str() );
        pimpl_->router->noteDropped( topic, 1 );
        return false;
    }
    pimpl_->router->routePublish( topic, data, size, scope );
    return true;
}

bool CoreBackend::routePublishShm( const std::string& topic,
                                    ShmBuffer& buf,
                                    PubScope scope )
{
    if ( !pimpl_->router || !pimpl_->shm )
    {
        return false;
    }
    // 发布层 ACL（DESIGN §12 生效点 4；同机 SHM 路径同样过 ACL，不能绕过）。
    if ( !pimpl_->acl.allowTopic( topic ) )
    {
        YYMW_CORE_LOG( 1, "acl: shm publish to '%s' denied", topic.c_str() );
        pimpl_->router->noteDropped( topic, 1 );
        return false;
    }
    pimpl_->router->noteShmPublished( topic );
    return pimpl_->routePublishShm( topic, buf, scope );
}

std::uint64_t CoreBackend::registerSubscriber(
    const std::string& pattern,
    std::uint8_t reliability,
    std::uint8_t transports,
    std::uint8_t priority,
    std::uint16_t deadline_ms,
    std::function<void( const Message& )> handler,
    bool remote_only )
{
    SubInfo q;
    q.pattern     = pattern;
    q.reliability = reliability;
    q.transports  = transports;
    q.priority    = priority;
    q.deadline_ms = deadline_ms;
    auto lane     = pimpl_->exec.makeLane();
    std::uint64_t id = pimpl_->reg.addLocal(
        pattern, q, std::move( handler ), lane, remote_only );
    pimpl_->broadcastSub( pattern, q );
    pimpl_->syncRegistryTopics();  // 同机零配置自动建连数据源（DESIGN_OPT
                                     // §3.0）
    return id;
}

void CoreBackend::unregisterSubscriber( std::uint64_t id,
                                         const std::string& pattern )
{
    // backend shutdown 后组件残留的注销调用 → 无害 no-op（mw shutdown
    // 顺序加固）。
    if ( !pimpl_->initialized.load() )
    {
        return;
    }
    pimpl_->reg.removeLocal( id );
    pimpl_->broadcastUnsub( pattern );
    pimpl_->syncRegistryTopics();
}

std::uint16_t CoreBackend::listenPort() const
{
    return pimpl_->tcp ? pimpl_->tcp->listenPort() : 0;
}

bool CoreBackend::hasRemoteSubscriber( const std::string& topic )
{
    return !pimpl_->reg.peersMatching( topic ).empty();
}

std::size_t CoreBackend::remoteSubscriberCount( const std::string& topic )
{
    return pimpl_->reg.peersMatching( topic ).size();
}

bool CoreBackend::hasRemoteService( const std::string& service )
{
    auto& I = *pimpl_;
    std::lock_guard<std::mutex> lk( I.rpc_m );
    auto it = I.rpc_remote_svcs.find( service );
    return it != I.rpc_remote_svcs.end() && !it->second.empty();
}

bool CoreBackend::hasService( const std::string& service )
{
    return pimpl_->serviceAvailable( service );
}

std::unique_ptr<IBackendManager> createCoreBackend( const Config& config )
{
    return std::make_unique<CoreBackend>( config );
}

}  // namespace yymw
