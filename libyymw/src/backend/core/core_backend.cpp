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
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>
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
#include "node_context.h"
#include "qos_scheduler.h"
#include "router.h"
#include "rpc_dispatcher.h"
#include "shm_global_registry.h"
#include "shm_plane.h"
#include "topic_matcher.h"
#include "topic_registry.h"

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

std::string strip_scheme( const std::string& ep )
{
    // "tcp/1.2.3.4:7447" → "1.2.3.4:7447"；裸 "ip:port" 原样返回
    auto p = ep.find( '/' );
    return p == std::string::npos ? ep : ep.substr( p + 1 );
}

bool parse_host_port( const std::string& s,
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
    // 允许 port==0（监听时由内核分配临时端口）；连接侧另行校验 port>0
    return !host->empty() && pv >= 0 && pv <= 65535;
}

}  // namespace

// =============================================================================
// CoreBackend::Impl — 组件编排与帧分发
// =============================================================================
struct CoreBackend::Impl
{
    struct PeerRuntime
    {
        std::string node_id;
        std::string host_id;
        std::uint32_t caps = 0;
        std::string endpoint;
    };

    explicit Impl( const Config& cfg )
        : config( cfg )
    {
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
    // 链路监控（DESIGN LINK_MONITOR §4.2/§4.5）：拔线秒级上报 link_down、
    // 插回重触发启动握手（注册表扫描 + beacon 通告）自动恢复。
    std::unique_ptr<NetworkInformation> netmon;
    std::atomic<bool> link_down_ { false };
    std::atomic<std::uint32_t> last_transport_error_ {
        static_cast<std::uint32_t>( ErrorCode::Ok )
    };
    // 对端上/下线事件回调（不依赖 enable_discovery；§4.4）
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

    // ---- 帧分发 ----
    void on_frame( const std::string& node_id,
                   Frame& f,
                   const char* transport_tag = "tcp" )
    {
        switch ( f.type )
        {
            case core::MSG_SUB :
            {
                SubInfo s;
                if ( core::decode_sub( f.payload, s ) )
                {
                    // 订阅层 ACL（DESIGN §12 生效点 3）：SUB pattern 命中
                    // deny/allow 规则 → 拒绝登记。
                    if ( !acl.allow_topic( s.pattern ) )
                    {
                        YYMW_CORE_LOG( 1,
                                       "acl: remote sub '%s' from %s denied",
                                       s.pattern.c_str(),
                                       node_id.c_str() );
                        break;
                    }
                    reg.add_remote( node_id, s );
                }
                break;
            }
            case core::MSG_UNSUB :
            {
                std::string pattern;
                if ( core::decode_unsub( f.payload, pattern ) )
                {
                    reg.remove_remote( node_id, pattern );
                }
                break;
            }
            case core::MSG_DATA :
                if ( router )
                {
                    router->on_data( node_id, f, transport_tag );
                }
                break;
            case core::MSG_SHM_DATA :
                on_shm_frame( node_id, f );
                break;
            case core::MSG_RPC_REQ :
                handle_rpc_req( node_id, f );
                break;
            case core::MSG_RPC_REP :
                handle_rpc_rep( f );
                break;
            case core::MSG_SVC_ADVERTISE :
                handle_svc_advertise( node_id, f.topic );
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
                    tcp->graceful_close( node_id );
                }
                break;
            default :
                break;  // PING/PONG 等于后续里程碑接入
        }
    }

    // 收到同机零拷贝描述符帧：解析 src + 描述符，attach 后去重投递（引用随
    // Message 生命周期）。
    void on_shm_frame( const std::string& from_node, Frame& f )
    {
        if ( !shm )
        {
            return;
        }
        std::string src;
        std::string desc_bytes;
        if ( !core::split_shm_payload( f.payload, src, desc_bytes ) )
        {
            return;
        }
        yyshm::Descriptor desc {};
        if ( !core::ShmPlane::deserialize_desc( desc_bytes, desc ) )
        {
            shm->note_attach_fail();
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
        shm->note_received();
        router->deliver_shm( src, std::move( seg ), f.topic, f.seq );
    }

    [[nodiscard]] bool peer_is_local( const std::string& node_id )
    {
        std::lock_guard<std::mutex> lk( peers_m );
        auto it = peers.find( node_id );
        return it != peers.end() && it->second.host_id == ctx.host_id;
    }

    // 同机对端且双方均通告 UDS 能力 → 该对端的数据帧优先走 UDS 通道（DESIGN
    // §6.2）。
    [[nodiscard]] bool ipc_ready_for( const std::string& node_id )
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
    void sync_registry_topics()
    {
        std::vector<std::string> pubs = reg.all_local_pubs();
        std::vector<std::string> subs;
        {
            auto local = reg.all_local();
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
                pubs.push_back( kv.first );  // RPC server 提供的服务名
            }
            for ( auto& s : rpc_client_svcs_ )
            {
                subs.push_back( s );  // RPC client 关心的服务名
            }
        }
        if ( registry && registry->active() )
        {
            registry->update_topics( pubs, subs );
        }
        if ( discovery )
        {
            core::BeaconTopics t;
            t.pubs = std::move( pubs );
            t.subs = std::move( subs );
            discovery->set_self_topics( std::move( t ) );
        }
    }

    // 单轮扫描：注册表存活节点 × 本地 pub/sub 兴趣匹配 → 自动直连。
    // 发起方裁决：uuid 字典序小者优先，防双方同时互拨（重复连接由 HELLO
    // 去重兜底）。
    void autoconnect_scan()
    {
        auto nodes = registry->list_alive();
        auto subs  = reg.all_local();
        auto pubs  = reg.all_local_pubs();
        if ( nodes.empty() || ( subs.empty() && pubs.empty() ) )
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
            if ( !acl.allow_peer( n.name, "127.0.0.1" ) )
            {
                continue;
            }
            // 兴趣匹配：我的 sub pattern × 对端 pub topic；我的 pub topic ×
            // 对端 sub pattern
            bool interest = false;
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
            bool i_should_dial = false;
            if ( ctx.uuid_hex < n.node_id )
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
    void on_discovery_announce( const core::DiscoveredNode& n )
    {
        if ( !acl.allow_peer( n.name, n.ctrl_ip ) )
        {
            return;
        }
        if ( n.pub_topics.empty() && n.sub_patterns.empty() )
        {
            return;  // 对端主题超限仅带 digest（M1 不做 digest 粗筛建连）
        }
        bool interest = false;
        for ( auto& s : reg.all_local() )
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
            std::vector<std::string> pubs = reg.all_local_pubs();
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
        // 匹配回发快路径：对首见 (uuid, topics_version) 单播回发自身通告
        {
            std::lock_guard<std::mutex> lk( ann_m );
            auto it = ann_seen_.find( n.uuid_hex );
            if ( it == ann_seen_.end() || it->second != n.topics_version )
            {
                ann_seen_[ n.uuid_hex ] = n.topics_version;
                if ( discovery )
                {
                    discovery->poke_unicast( n.ctrl_ip, n.src_port );
                }
            }
        }
    }

    void autoconn_loop()
    {
        const std::uint32_t period = config.registry.heartbeat_ms > 200
                                         ? config.registry.heartbeat_ms
                                         : 200;
        while ( !autoconn_stop_.load() )
        {
            for ( std::uint32_t s = 0; s < period && !autoconn_stop_.load();
                  s += 20 )
            {
                pal::sleep_ms( 20 );
            }
            if ( !autoconn_stop_.load() && registry && registry->active() )
            {
                autoconnect_scan();
            }
        }
    }

    // 零拷贝发布：同机远端发送描述符帧，异机远端（fallback_copy）发送字节拷贝，
    // 本进程内订阅直接 attach 投递。返回是否至少送达一路。DESIGN §7。
    bool route_publish_shm( const std::string& topic, ShmBuffer& buf )
    {
        yyshm::Descriptor desc {};
        void* p         = nullptr;
        std::size_t len = 0;
        if ( !detail::ShmBufferAccess::inspect( buf, &desc, &p, &len ) )
        {
            return false;
        }
        const std::uint64_t seq      = router->next_seq();
        const std::string desc_bytes = core::ShmPlane::serialize_desc( desc );

        // 1) 同机远端：仅搬运描述符（零拷贝）。
        Frame f;
        f.type    = core::MSG_SHM_DATA;
        f.seq     = seq;
        f.topic   = topic;
        f.payload = core::encode_shm_payload(
            ctx.uuid_hex, desc_bytes.data(), desc_bytes.size() );
        const std::string shm_frame = core::encode_frame( f );

        // 2) 异机远端：回退拷贝（对端无法 attach 本机的 POSIX 段）。
        // 仅当确实存在非 SHM 对端时才构造 copy_frame（整帧 memcpy + CRC32），
        // 同机全 SHM 场景直接跳过，避免每帧白算 4MB 无效帧。
        const bool fallback = config.shm.fallback_copy;

        auto peers_list = reg.peers_matching( topic );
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
            // 同机对端描述符/拷贝帧优先走 UDS（DESIGN §6.2），失败回退 TCP。
            if ( use_shm )
            {
                if ( ipc_ready_for( peer )
                     && ipc->send_to_node( peer, shm_frame ) )
                {
                    continue;
                }
                if ( tcp )
                {
                    tcp->send_to_node( peer, shm_frame );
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
                        core::encode_data_payload( ctx.uuid_hex, p, len );
                    copy_frame       = core::encode_frame( c );
                    copy_frame_ready = true;
                }
                if ( ipc_ready_for( peer )
                     && ipc->send_to_node( peer, copy_frame ) )
                {
                    continue;
                }
                if ( tcp )
                {
                    tcp->send_to_node( peer, copy_frame );
                }
            }
        }

        // 3) 本进程内订阅者：attach 刚写入的 slot（引用 +1），去重后投递。
        auto seg = shm->attach( desc );
        if ( seg )
        {
            router->deliver_shm_local( topic, seg, ctx.uuid_hex, seq );
        }
        shm->note_published();
        return true;
    }

    void send_control( const std::string& node_id,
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
        tcp->send_to_node( node_id, core::encode_frame( f ) );
    }

    void replay_subs_to( const std::string& node_id )
    {
        auto subs = reg.all_local();
        for ( auto& s : subs )
        {
            if ( s )
            {
                send_control( node_id,
                              core::MSG_SUB,
                              s->pattern,
                              core::encode_sub( s->pattern,
                                                s->qos.reliability,
                                                s->qos.transports,
                                                s->qos.priority,
                                                s->qos.deadline_ms ) );
            }
        }
    }

    void broadcast_sub( const std::string& pattern, const SubInfo& q )
    {
        if ( !tcp )
        {
            return;
        }
        std::string payload = core::encode_sub(
            pattern, q.reliability, q.transports, q.priority, q.deadline_ms );
        for ( auto& node_id : tcp->connected_nodes() )
        {
            send_control( node_id, core::MSG_SUB, pattern, payload );
        }
    }

    void broadcast_unsub( const std::string& pattern )
    {
        if ( !tcp )
        {
            return;
        }
        std::string payload = core::encode_unsub( pattern );
        for ( auto& node_id : tcp->connected_nodes() )
        {
            send_control( node_id, core::MSG_UNSUB, pattern, payload );
        }
    }

    void on_peer_up( const std::string& node_id,
                     const std::string& name,
                     const std::string& host_id,
                     std::uint32_t caps,
                     const std::string& endpoint,
                     const std::string& remote_ip,
                     const std::string& udp_endpoint,
                     const std::string& ipc_endpoint )
    {
        // 连接层 ACL（DESIGN §12 生效点 2）：节点名 + 来源 IP
        // 校验，拒绝即关闭。
        if ( !acl.allow_peer( name, remote_ip ) )
        {
            YYMW_CORE_LOG( 1,
                           "acl: peer %s(%s) denied by node/ip rule, closing",
                           name.c_str(),
                           remote_ip.c_str() );
            if ( tcp )
            {
                tcp->close_node( node_id );
            }
            return;
        }
        {
            std::lock_guard<std::mutex> lk( peers_m );
            PeerRuntime pr;
            pr.node_id       = node_id;
            pr.host_id       = host_id;
            pr.caps          = caps;
            pr.endpoint      = endpoint;
            peers[ node_id ] = pr;
        }
        // 依据 HELLO 通告的 UDP 端点登记数据报对端地址（通告 IP 为通配时用 TCP
        // 远端 IP 兜底）。
        register_udp_peer( node_id, udp_endpoint, remote_ip );
        // 同机且对端通告 UDS 端点 → 登记 IPC 对端（后续数据帧走 UDS，DESIGN
        // §6.2）。
        if ( ipc && host_id == ctx.host_id && ( caps & core::kCapIpc ) != 0
             && !ipc_endpoint.empty() )
        {
            ipc->add_peer( node_id, strip_scheme( ipc_endpoint ) );
        }
        // 建连后重放本机订阅，保证"订阅先于/晚于建连"竞态均可组网（DESIGN
        // §13.3）
        replay_subs_to( node_id );
        // 建连后向新对端通告本机全部 RPC 服务（DESIGN §8/§13.3）
        replay_svcs_to( node_id );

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
                pi.metadata  = metadata_of( node_id );
                cb( pi );
            }
        }
    }

    // 链路状态变化（DESIGN LINK_MONITOR §4.5）：down → 秒级上报 + 暂停拨号；
    // up → 重触发启动握手（注册表扫描 + beacon 通告 + 持久目标重拨）。
    void on_link_state( Reachability r, const NetworkStatus& s )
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
                tcp->set_dial_paused( true );
                // 仅断开跨机对端：同机（loopback/UDS/SHM）路径不受网线影响
                for ( auto& kv : peers_snapshot() )
                {
                    if ( kv.second.host_id != ctx.host_id )
                    {
                        tcp->drop_node( kv.first,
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
                tcp->set_dial_paused( false );
                tcp->redial_persistent();  // 静态目标：清退避立即重拨
            }
            autoconnect_scan();  // 零配置同机路径：重放注册表扫描建连
            if ( discovery && discovery->running() )
            {
                discovery->poke();  // 零配置跨机路径：立即补发 beacon 通告
            }
        }
    }

    std::vector<std::pair<std::string, PeerRuntime>> peers_snapshot()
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

    void on_peer_down( const std::string& node_id,
                       const std::string& reason = "disconnect",
                       ErrorCode code = ErrorCode::TransportDisconnected )
    {
        reg.clear_remote( node_id );
        dedup.forget( node_id );
        // RPC：该对端提供的所有服务下线，在途调用按 TransportError 结算（DESIGN
        // §8/§13.7）。
        remove_node_from_svcs( node_id );
        if ( rpc_disp )
        {
            rpc_disp->fail_node(
                node_id, RpcStatus::TransportError, "peer disconnected" );
        }
        if ( udp )
        {
            udp->remove_peer( node_id );  // 不再向已断开的对端发数据报
        }
        if ( ipc )
        {
            ipc->remove_peer( node_id );  // 同步摘除 UDS 对端登记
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
        // BYE 优先（§3.0.1 要点 6）：graceful_close 也带 "bye" 上报，此处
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

    std::string metadata_of( const std::string& node_id )
    {
        std::lock_guard<std::mutex> lk( disc_m );
        auto it = disc_meta.find( node_id );
        return it != disc_meta.end() ? it->second : std::string();
    }

    // 解析对端 HELLO 的 udp_endpoint（"udp/ip:port"），登记到 UDP 传输。ip
    // 为空/0.0.0.0 时用 TCP 连接远端 IP 兜底；无 udp
    // 传输或解析失败则忽略（数据自动回退 TCP）。
    void register_udp_peer( const std::string& node_id,
                            const std::string& udp_endpoint,
                            const std::string& remote_ip )
    {
        if ( !udp || udp_endpoint.empty() )
        {
            return;
        }
        std::string host;
        std::uint16_t port = 0;
        if ( !parse_host_port( strip_scheme( udp_endpoint ), &host, &port )
             || port == 0 )
        {
            return;
        }
        if ( host.empty() || host == "0.0.0.0" )
        {
            host = remote_ip.empty() ? std::string( "127.0.0.1" ) : remote_ip;
        }
        udp->add_peer( node_id, host, port );
    }

    std::size_t peer_count() const
    {
        std::lock_guard<std::mutex> lk( peers_m );
        return peers.size();
    }

    // ---- RPC 内部实现（M5）----
    void send_frame_to( const std::string& node_id, const Frame& f )
    {
        if ( tcp )
        {
            tcp->send_to_node( node_id, core::encode_frame( f ) );
        }
    }

    // 服务端：收到请求，交给 handler（在 rpc_lane
    // 上串行，不阻塞传输线程），应答原路返回。
    void handle_rpc_req( const std::string& from_node, const Frame& f )
    {
        std::string src;
        std::string request;
        if ( !core::split_rpc_req( f.payload, src, request ) )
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
        if ( !acl.allow_topic( service ) )
        {
            Frame rep;
            rep.type    = core::MSG_RPC_REP;
            rep.corr_id = corr;
            rep.topic   = service;
            rep.payload = core::encode_rpc_rep(
                static_cast<std::uint8_t>( RpcStatus::NoService ),
                std::string() );
            send_frame_to( from_node, rep );
            return;
        }
        if ( !fn )
        {
            Frame rep;
            rep.type    = core::MSG_RPC_REP;
            rep.corr_id = corr;
            rep.topic   = service;
            rep.payload = core::encode_rpc_rep(
                static_cast<std::uint8_t>( RpcStatus::NoService ),
                std::string() );
            send_frame_to( from_node, rep );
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
            rep.payload = core::encode_rpc_rep( status, body );
            send_frame_to( from_node, rep );
        };
        exec.post( rpc_lane, std::move( task ) );
    }

    // 客户端：收到应答，结算在途调用。
    void handle_rpc_rep( const Frame& f )
    {
        std::uint8_t status = 0;
        std::string body;
        if ( !core::parse_rpc_rep( f.payload, status, body ) )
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

    void handle_svc_advertise( const std::string& node,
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

    void remove_node_from_svcs( const std::string& node )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        for ( auto& kv : rpc_remote_svcs )
        {
            auto& v = kv.second;
            v.erase( std::remove( v.begin(), v.end(), node ), v.end() );
        }
    }

    // 服务登记/注销（create/destroy RpcServer）；登记后向已连对端广播。
    void register_service( const std::string& service,
                           std::function<std::string( const std::string& )> fn )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            rpc_services[ service ] = std::move( fn );
        }
        if ( tcp )
        {
            for ( auto& node : tcp->connected_nodes() )
            {
                Frame a;
                a.type  = core::MSG_SVC_ADVERTISE;
                a.topic = service;
                send_frame_to( node, a );
            }
        }
    }

    void unregister_service( const std::string& service )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        rpc_services.erase( service );
    }

    // RPC 客户端服务名登记（通告为 sub pattern，跨机 RPC 按 key 建连）
    void register_rpc_client( const std::string& service )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            if ( !rpc_client_svcs_.insert( service ).second )
            {
                return;
            }
        }
        sync_registry_topics();
    }

    void unregister_rpc_client( const std::string& service )
    {
        {
            std::lock_guard<std::mutex> lk( rpc_m );
            if ( rpc_client_svcs_.erase( service ) == 0 )
            {
                return;
            }
        }
        sync_registry_topics();
    }

    // 新连接建立后向其通告本节点全部服务（与订阅重放同理，DESIGN §13.3）。
    void replay_svcs_to( const std::string& node )
    {
        std::lock_guard<std::mutex> lk( rpc_m );
        for ( auto& kv : rpc_services )
        {
            Frame a;
            a.type  = core::MSG_SVC_ADVERTISE;
            a.topic = kv.first;
            send_frame_to( node, a );
        }
    }

    bool find_local_handler(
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
    bool pick_service_node( const std::string& service, std::string& out_node )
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

    RpcResult rpc_call( const std::string& service,
                        const std::string& request,
                        std::uint64_t timeout_ms )
    {
        // 本机服务：直接同步调用（无网络往返）。
        std::function<std::string( const std::string& )> fn;
        if ( find_local_handler( service, fn ) )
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
        if ( !pick_service_node( service, node ) )
        {
            return RpcResult { RpcStatus::NoService,
                               std::string(),
                               "no service: " + service };
        }
        const std::uint32_t id       = rpc_disp->new_id();
        const std::uint64_t deadline = pal::now_ms() + timeout_ms;
        auto fut = rpc_disp->register_sync( id, node, deadline );
        Frame req;
        req.type    = core::MSG_RPC_REQ;
        req.corr_id = id;
        req.topic   = service;
        req.payload = core::encode_rpc_req( ctx.uuid_hex, request );
        if ( !tcp || !tcp->send_to_node( node, core::encode_frame( req ) ) )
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

    void rpc_call_async( const std::string& service,
                         const std::string& request,
                         std::function<void( const RpcResult& )> cb,
                         std::uint64_t timeout_ms )
    {
        std::function<std::string( const std::string& )> fn;
        if ( find_local_handler( service, fn ) )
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
        if ( !pick_service_node( service, node ) )
        {
            if ( cb )
            {
                cb( RpcResult { RpcStatus::NoService,
                                std::string(),
                                "no service: " + service } );
            }
            return;
        }
        const std::uint32_t id       = rpc_disp->new_id();
        const std::uint64_t deadline = pal::now_ms() + timeout_ms;
        rpc_disp->register_async( id, node, deadline, std::move( cb ) );
        Frame req;
        req.type    = core::MSG_RPC_REQ;
        req.corr_id = id;
        req.topic   = service;
        req.payload = core::encode_rpc_req( ctx.uuid_hex, request );
        if ( !tcp || !tcp->send_to_node( node, core::encode_frame( req ) ) )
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
    CorePublisherBackend( CoreBackend* be, std::string topic )
        : be_( be )
        , topic_( std::move( topic ) )
    {
    }

    ~CorePublisherBackend() override { shutdown(); }

    bool publish( const void* data, std::size_t size ) override
    {
        if ( !be_ )
        {
            return false;
        }
        bool ok = be_->route_publish( topic_, data, size );
        if ( ok )
        {
            published_.fetch_add( 1, std::memory_order_relaxed );
        }
        else
        {
            fails_.fetch_add( 1, std::memory_order_relaxed );
            last_fail_.store( static_cast<std::uint32_t>(
                be_->last_transport_error() ) );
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
        if ( buffer.is_shm() )
        {
            // 零拷贝描述符路径（同机多发 + 异机回退拷贝）。DESIGN §7。
            ok = be_->route_publish_shm( topic_, buffer );
            if ( ok )
            {
                shm_published_.fetch_add( 1, std::memory_order_relaxed );
            }
        }
        else
        {
            ok = be_->route_publish( topic_, buffer.data(), buffer.size() );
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
                static_cast<std::uint32_t>( be_->last_transport_error() ) );
        }
        return ok;
    }

    void shutdown() override
    {
        if ( be_ )
        {
            be_->unregister_publisher(
                topic_ );  // 同步注册表槽主题集合（同机自动建连）
            be_ = nullptr;
        }
    }

    bool allocate_shm( std::size_t size,
                       ShmBuffer& out,
                       std::string* err ) override
    {
        if ( !be_ )
        {
            return false;
        }
        auto* provider = be_->shm_provider();
        if ( !provider )
        {
            if ( err )
            {
                *err = "core backend: shm plane unavailable";
            }
            return false;
        }
        out = detail::ShmBufferAccess::make_shm( *provider, size, err );
        return out.valid();
    }

    [[nodiscard]] std::size_t shm_threshold() const override
    {
        return be_ ? be_->get_config().shm.threshold : SIZE_MAX;
    }

    [[nodiscard]] std::uint64_t published_count() const override
    {
        return published_.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t shm_published_count() const override
    {
        return shm_published_.load( std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t alloc_failures() const override
    {
        return fails_.load( std::memory_order_relaxed );
    }

    // 最近一次 publish 失败时的传输层错误码（LINK_MONITOR §4.4）
    [[nodiscard]] ErrorCode last_error() const override
    {
        return static_cast<ErrorCode>(
            last_fail_.load( std::memory_order_relaxed ) );
    }

private:
    CoreBackend* be_;
    std::string topic_;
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
            be_->unregister_subscriber( id_, pattern_ );
            be_ = nullptr;
        }
    }

    [[nodiscard]] std::uint64_t received_count() const override
    {
        return recv_ ? recv_->load( std::memory_order_relaxed ) : 0;
    }

    [[nodiscard]] std::uint64_t shm_received_count() const override
    {
        return 0;
    }

    [[nodiscard]] std::uint64_t attach_failures() const override { return 0; }

    [[nodiscard]] std::uint64_t duplicate_dropped() const override { return 0; }

private:
    CoreBackend* be_;
    std::uint64_t id_;
    std::string pattern_;
    std::shared_ptr<std::atomic<std::uint64_t>> recv_;
};

// =============================================================================
// RPC backends（M5，DESIGN §8）
//   server：构造登记 service→handler，析构/shutdown 注销；
//   client：call/call_async 委派 CoreBackend 的在途派发（同步 future +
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
            be_->register_rpc_service( service_, std::move( handler ) );
        }
    }

    ~CoreRpcServerBackend() override { shutdown(); }

    void shutdown() override
    {
        if ( be_ )
        {
            be_->unregister_rpc_service( service_ );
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
            be_->unregister_rpc_client(
                service_ );  // 同步通告主题（跨机 RPC 按 key 建连）
            be_ = nullptr;
        }
    }

    std::string call( const std::string& request,
                      std::uint64_t timeout_ms ) override
    {
        return be_ ? be_->rpc_call( service_, request, timeout_ms ).value
                   : std::string();
    }

    void call_async( const std::string& request,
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
        be_->rpc_call_async(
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

    RpcResult call_result( const std::string& request,
                           std::uint64_t timeout_ms ) override
    {
        if ( !be_ )
        {
            return RpcResult { RpcStatus::TransportError,
                               std::string(),
                               "backend closed" };
        }
        return be_->rpc_call( service_, request, timeout_ms );
    }

    void call_async_result( const std::string& request,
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
        be_->rpc_call_async(
            service_, request, std::move( reply ), timeout_ms );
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
    auto& I = *pimpl_;
    I.ctx.init( I.config );
    I.acl.configure( I.config.acl );  // ACL 白/黑名单（DESIGN §12）
    I.exec.start( 2 );

    // RPC（M5，DESIGN §8）：服务端 handler 串行 lane +
    // 客户端在途派发器（超时监控线程）。
    I.rpc_lane = I.exec.make_lane();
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
    // Router.on_data(udp)。
    if ( I.config.net.enable_udp )
    {
        I.udp = std::make_unique<core::DatagramTransport>(
            I.ctx, core::DatagramTransport::Mode::Udp );
        I.udp->set_frame_sink( [ this ]( const std::string& node, Frame& f )
                               { pimpl_->on_frame( node, f, "udp" ); } );
        std::uint16_t uport = 0;
        if ( I.udp->open_bind( "0.0.0.0", 0, &uport ) )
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
    // 回环。
    if ( I.config.net.ipc_mode == "uds" )
    {
#if !defined( _WIN32 )
        I.ipc = std::make_unique<core::IpcTransport>( I.ctx );
        I.ipc->set_frame_sink( [ this ]( const std::string& node, Frame& f )
                               { pimpl_->on_frame( node, f, "ipc" ); } );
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
#endif
    }

    I.tcp = std::make_unique<core::TcpTransport>( I.ctx );
    I.tcp->set_handlers(
        [ this ]( const std::string& node, Frame& f )
        { pimpl_->on_frame( node, f, "tcp" ); },
        [ this ]( const std::string& node,
                  const std::string& name,
                  const std::string& host,
                  std::uint32_t caps,
                  const std::string& ep,
                  const std::string& remote_ip,
                  const std::string& udp_ep,
                  const std::string& ipc_ep )
        {
            pimpl_->on_peer_up(
                node, name, host, caps, ep, remote_ip, udp_ep, ipc_ep );
        },
        [ this ]( const std::string& node,
                  const std::string& reason,
                  ErrorCode code )
        { pimpl_->on_peer_down( node, reason, code ); } );

    // 监听端点：net.tcp_listen 优先，否则由
    // listen_endpoint（"tcp/ip:port"）解析
    std::string listen = I.config.net.tcp_listen;
    if ( listen.empty() )
    {
        listen = strip_scheme( I.config.listen_endpoint );
    }
    if ( !listen.empty() )
    {
        std::string ip;
        std::uint16_t port = 0;
        if ( parse_host_port( listen, &ip, &port ) )
        {
            std::uint16_t actual = 0;
            if ( !I.tcp->start_listen( ip, port, &actual ) )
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
        if ( !I.tcp->start_listen( "0.0.0.0", 0, &actual ) )
        {
            YYMW_CORE_LOG( 1,
                           "core backend: auto listen failed, same-host auto "
                           "connect limited" );
        }
    }

    I.router =
        std::make_unique<core::Router>( I.ctx, I.reg, I.dedup, I.exec, *I.tcp );
    // 启用 BestEffort 数据报次级通道（若 udp 可用）
    I.router->set_besteffort_channel( I.udp.get(), I.qos.get() );
    // 启用同机 UDS 数据通道（若可用）：同机对端 DATA 帧优先走 UDS
    if ( I.ipc )
    {
        I.router->set_local_channel(
            I.ipc.get(),
            [ this ]( const std::string& node )
            { return pimpl_->ipc_ready_for( node ); } );
    }

    // 静态连接目标：connect_endpoint（对端 publish/listen 端点）。
    // persistent=true：持久重连目标——对端崩溃重启后自动重拨恢复（DESIGN
    // §6.2）。
    std::string conn = strip_scheme( I.config.connect_endpoint );
    if ( !conn.empty() )
    {
        std::string host;
        std::uint16_t port = 0;
        if ( parse_host_port( conn, &host, &port ) && port > 0 )
        {
            I.tcp->connect( host, port, true );
        }
    }

    // 链路监控（DESIGN LINK_MONITOR §4.2/§4.5）：内部周期探测网卡链路。
    // 拔线 → 秒级上报 link_down + 暂停拨号；插回 → 重触发启动握手自动恢复。
    if ( I.config.net.link_monitor.enabled )
    {
        I.netmon = std::make_unique<NetworkInformation>();
        I.netmon->set_callback(
            [ this ]( Reachability r, const NetworkStatus& s )
            { pimpl_->on_link_state( r, s ); } );
        I.netmon->start( I.config.net.link_monitor.interval_ms );
    }

    // 本机全局注册表（M4，DESIGN §9.2）：登记本节点 + 心跳 + 异常回收。全系统
    // 唯一段（同机进程按 config.registry.segment_name 共享）。失败（容量满/平台
    // 不支持）→ 退化到纯网络发现。
    if ( I.config.registry.enabled )
    {
        core::ShmGlobalRegistry::Options ro;
        ro.segment_name = I.config.registry.segment_name;
        ro.max_nodes    = I.config.registry.max_nodes;
        ro.heartbeat_ms = I.config.registry.heartbeat_ms;
        ro.dead_ms      = I.config.registry.dead_ms;
        core::LocalNodeReg self;
        self.node_id   = I.ctx.uuid_hex;
        self.name      = I.ctx.name;
        self.host_id   = I.ctx.host_id;
        self.caps      = I.ctx.caps;
        self.ctrl_port = I.ctx.tcp_port;
        self.udp_port  = I.ctx.udp_port;
        I.registry     = std::make_unique<core::ShmGlobalRegistry>();
        I.registry->set_dead_callback(
            [ this ]( const std::string& node )
            {
                pimpl_->on_peer_down(
                    node );  // 与 TCP 断开经 peers 映射天然去重
            } );
        if ( !I.registry->open( ro, self ) )
        {
            I.registry.reset();
        }
    }

    // 零配置同机自动建连（DESIGN_OPT §3.0）：注册表可用时启动周期扫描线程。
    if ( I.registry && I.registry->active() && I.config.registry.auto_connect )
    {
        I.sync_registry_topics();  // 登记启动期已创建的 pub/sub
        I.autoconn_stop_.store( false );
        I.autoconn_th_ = std::thread( &Impl::autoconn_loop, &I );
    }

    I.initialized.store( true );
    return true;
}

void CoreBackend::shutdown()
{
    if ( !pimpl_->initialized.exchange( false ) )
    {
        return;
    }
    auto& I = *pimpl_;
    // 优雅退出（§3.0.1 要点 6）：向已连接对端发 MSG_BYE，对端据此优雅清理
    if ( I.tcp )
    {
        core::Frame bye;
        bye.type                = core::MSG_BYE;
        const std::string bytes = core::encode_frame( bye );
        for ( auto& node : I.tcp->connected_nodes() )
        {
            I.tcp->send_to_node( node, bytes );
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
    I.autoconn_stop_.store(
        true );  // 先停同机自动建连扫描（避免访问已注销的注册表）
    if ( I.autoconn_th_.joinable() )
    {
        I.autoconn_th_.join();
        I.autoconn_th_ = {};
    }
    I.registry.reset();  // 注销本节点槽位，停心跳/回收线程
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
    I.reg.clear_all();
    {
        std::lock_guard<std::mutex> lk( I.peers_m );
        I.peers.clear();
    }
}

bool CoreBackend::is_initialized() const
{
    return pimpl_->initialized.load();
}

const Config& CoreBackend::get_config() const
{
    return pimpl_->config;
}

const char* CoreBackend::backend_name() const
{
    return "core";
}

ShmMode CoreBackend::effective_shm_mode() const
{
    return pimpl_->shm ? ShmMode::External : ShmMode::Disabled;
}

yyshm::ShmCapability CoreBackend::shm_capability() const
{
    return yyshm::ShmCapability {};
}

yyshm::Provider* CoreBackend::shm_provider()
{
    return pimpl_->shm ? pimpl_->shm->provider() : nullptr;
}

std::unique_ptr<IPublisherBackend> CoreBackend::create_publisher(
    const std::string& topic )
{
    // 登记本机发布表并同步注册表槽（同机零配置 topic 自动建连数据源，DESIGN_OPT
    // §3.0）
    pimpl_->reg.add_local_pub( topic );
    pimpl_->sync_registry_topics();
    return std::make_unique<CorePublisherBackend>( this, topic );
}

void CoreBackend::unregister_publisher( const std::string& topic )
{
    if ( !pimpl_->initialized.load() )
    {
        return;  // backend shutdown 后 no-op
    }
    pimpl_->reg.remove_local_pub( topic );
    pimpl_->sync_registry_topics();
}

std::unique_ptr<ISubscriberBackend> CoreBackend::create_subscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler )
{
    return create_subscriber( topic, std::move( handler ), std::string() );
}

std::unique_ptr<ISubscriberBackend> CoreBackend::create_subscriber(
    const std::string& topic,
    Subscriber::MessageHandler handler,
    const std::string& connect_endpoint )
{
    // 订阅层 ACL（DESIGN §12 生效点 3）：本机订阅 pattern 命中 deny/allow
    // 规则 → 拒绝创建（mw 层返回 nullptr）。
    if ( !pimpl_->acl.allow_topic( topic ) )
    {
        YYMW_CORE_LOG( 1, "acl: local subscribe '%s' denied", topic.c_str() );
        return nullptr;
    }
    // 定向订阅：若给出对端端点，确保已建立到该端点的 TCP 连接（持久重连目标）
    if ( !connect_endpoint.empty() && pimpl_->tcp )
    {
        std::string host;
        std::uint16_t port = 0;
        if ( parse_host_port( strip_scheme( connect_endpoint ), &host, &port )
             && port > 0 )
        {
            pimpl_->tcp->connect( host, port, true );
        }
    }

    auto recv        = std::make_shared<std::atomic<std::uint64_t>>( 0 );
    auto user        = std::move( handler );
    std::uint64_t id = register_subscriber(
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

std::unique_ptr<IRpcServerBackend> CoreBackend::create_rpc_server(
    const std::string& service,
    std::function<std::string( const std::string& )> handler )
{
    // RPC ACL（DESIGN §12 生效点 5）：service 名按 topic 规则校验。
    if ( !pimpl_->acl.allow_topic( service ) )
    {
        YYMW_CORE_LOG( 1, "acl: rpc service '%s' denied", service.c_str() );
        return nullptr;
    }
    return std::make_unique<CoreRpcServerBackend>(
        this, service, std::move( handler ) );
}

std::unique_ptr<IRpcClientBackend> CoreBackend::create_rpc_client(
    const std::string& service )
{
    pimpl_->register_rpc_client(
        service );  // 通告为 sub pattern（跨机 RPC 按 key 建连）
    return std::make_unique<CoreRpcClientBackend>( this, service );
}

void CoreBackend::register_rpc_client( const std::string& service )
{
    {
        std::lock_guard<std::mutex> lk( pimpl_->rpc_m );
        if ( !pimpl_->rpc_client_svcs_.insert( service ).second )
        {
            return;
        }
    }
    pimpl_->sync_registry_topics();
}

void CoreBackend::unregister_rpc_client( const std::string& service )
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
    pimpl_->sync_registry_topics();
}

// ---- RPC 内部接口委派（backend 类经此访问 Impl，DESIGN §8）----
void CoreBackend::register_rpc_service(
    const std::string& service,
    std::function<std::string( const std::string& )> fn )
{
    pimpl_->register_service( service, std::move( fn ) );
}

void CoreBackend::unregister_rpc_service( const std::string& service )
{
    if ( !pimpl_->initialized.load() )
    {
        return;  // shutdown 后 no-op
    }
    pimpl_->unregister_service( service );
}

RpcResult CoreBackend::rpc_call( const std::string& service,
                                 const std::string& request,
                                 std::uint64_t timeout_ms )
{
    if ( !pimpl_->initialized.load() || !pimpl_->rpc_disp )
    {
        return RpcResult { RpcStatus::TransportError,
                           std::string(),
                           "backend not initialized" };
    }
    return pimpl_->rpc_call( service, request, timeout_ms );
}

void CoreBackend::rpc_call_async( const std::string& service,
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
    pimpl_->rpc_call_async( service, request, std::move( cb ), timeout_ms );
}

bool CoreBackend::enable_discovery( const std::string& metadata,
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

    // 启动 beacon 发现（M4，DESIGN §9.1）：组播 + 静态单播兜底，租约淘汰。
    // 已启动或平台不支持 socket → 仅保留回调（TCP 静态连接仍可触发上/下线）。
    if ( !pimpl_->discovery )
    {
        const auto& d = pimpl_->config.discovery;
        core::DiscoveryOptions opt;
        opt.enabled     = d.enabled;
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
        pimpl_->discovery->set_self_metadata( metadata );
        pimpl_->discovery->set_callbacks(
            [ this ]( const core::DiscoveredNode& n )
            {
                // 发现层 ACL（DESIGN §12 生效点 1）：被 deny 的节点收到 beacon
                // 直接忽略（不登记、不建连）。建连由 on_announce 按 key
                // 匹配驱动。
                if ( !pimpl_->acl.allow_peer( n.name, n.ctrl_ip ) )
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
                // leave beacon 与 TCP BYE/FIN 语义重复：TCP 仍连接时以 BYE/FIN
                // 为准 （保证 reason="bye" 可确定性上报）；beacon-only 对端仍由
                // leave 清理。
                if ( reason == "leave" && pimpl_->tcp
                     && pimpl_->tcp->is_node_connected( uuid ) )
                {
                    return;
                }
                pimpl_->on_peer_down(
                    uuid,
                    reason,
                    reason == "lease_timeout" ? ErrorCode::DiscoveryLeaseExpired
                                              : ErrorCode::DiscoveryPeerNotFound );
            },
            [ this ]( const core::DiscoveredNode& n )
            {
                // 无状态匹配建连（DESIGN_OPT §3.0.1）：每拍通告即评估
                pimpl_->on_discovery_announce( n );
            } );
        pimpl_->discovery->start( opt );
        // discovery 已启动 → 把本机主题喂给 beacon（含即时补发一拍）
        pimpl_->sync_registry_topics();
    }
    return true;
}

bool CoreBackend::update_discovery_metadata( const std::string& metadata )
{
    std::lock_guard<std::mutex> lk( pimpl_->disc_m );
    pimpl_->discovery_metadata = metadata;
    if ( pimpl_->discovery )
    {
        pimpl_->discovery->set_self_metadata( metadata );
    }
    return true;
}

void CoreBackend::disable_discovery()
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
}

bool CoreBackend::set_peer_event_callback( PeerEventCallback cb )
{
    std::lock_guard<std::mutex> lk( pimpl_->pev_m );
    pimpl_->on_peer_event = std::move( cb );
    return true;
}

ErrorCode CoreBackend::last_transport_error() const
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
    const std::uint64_t start = pal::now_ms();
    while ( I.qos->pending_total() > 0 )
    {
        if ( pal::now_ms() - start >= budget )
        {
            return I.qos->pending_total() == 0;
        }
        pal::sleep_ms( 2 );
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
        s.tcp_sent = pimpl_->tcp->sent_frames();
        s.tcp_recv = pimpl_->tcp->recv_frames();
    }
    if ( pimpl_->udp )
    {
        s.udp_sent = pimpl_->udp->sent_frames();
        s.udp_recv = pimpl_->udp->recv_frames();
    }
    if ( pimpl_->ipc )
    {
        s.ipc_sent = pimpl_->ipc->sent_frames();
        s.ipc_recv = pimpl_->ipc->recv_frames();
    }
    if ( pimpl_->shm )
    {
        s.shm_published = pimpl_->shm->published();
        s.shm_received  = pimpl_->shm->received();
    }
    if ( pimpl_->router )
    {
        s.net_dropped = pimpl_->router->dup_dropped();
    }
    // QoS 队列丢帧（深度/截止/寿命/无对端）计入网络丢帧总数（DESIGN §13）。
    if ( pimpl_->qos )
    {
        auto qs = pimpl_->qos->snapshot_stats();
        s.net_dropped += qs.dropped_depth + qs.dropped_deadline
                         + qs.dropped_lifespan + qs.dropped_no_peer + qs.failed;
    }
    s.peers_connected = static_cast<std::uint64_t>( pimpl_->peer_count() );
    // 主题级指标（DESIGN §3.3）：Router 聚合的逐主题 published/received/
    // dropped/dedup_dropped。reassemble_timeouts 在订阅端重组器内（mw 层），
    // 经 Subscriber::chunked_dropped_frames() 查询，此处不重复计数。
    if ( pimpl_->router )
    {
        s.topics = pimpl_->router->topic_stats();
    }
    return s;
}

std::vector<LocalNodeInfo> CoreBackend::local_nodes() const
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
    if ( pimpl_->registry && pimpl_->registry->active() )
    {
        for ( auto& rn : pimpl_->registry->list_alive() )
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
    return out;
}

// ---- 内部接口 ----
bool CoreBackend::route_publish( const std::string& topic,
                                 const void* data,
                                 std::size_t size )
{
    if ( !pimpl_->router )
    {
        return false;
    }
    // 发布层 ACL（DESIGN §12 生效点 4）：本机发布前校验 topic 允许发布。
    if ( !pimpl_->acl.allow_topic( topic ) )
    {
        YYMW_CORE_LOG( 1, "acl: publish to '%s' denied", topic.c_str() );
        pimpl_->router->note_dropped( topic, 1 );
        return false;
    }
    pimpl_->router->route_publish( topic, data, size );
    return true;
}

bool CoreBackend::route_publish_shm( const std::string& topic, ShmBuffer& buf )
{
    if ( !pimpl_->router || !pimpl_->shm )
    {
        return false;
    }
    // 发布层 ACL（DESIGN §12 生效点 4；同机 SHM 路径同样过 ACL，不能绕过）。
    if ( !pimpl_->acl.allow_topic( topic ) )
    {
        YYMW_CORE_LOG( 1, "acl: shm publish to '%s' denied", topic.c_str() );
        pimpl_->router->note_dropped( topic, 1 );
        return false;
    }
    pimpl_->router->note_shm_published( topic );
    return pimpl_->route_publish_shm( topic, buf );
}

std::uint64_t CoreBackend::register_subscriber(
    const std::string& pattern,
    std::uint8_t reliability,
    std::uint8_t transports,
    std::uint8_t priority,
    std::uint16_t deadline_ms,
    std::function<void( const Message& )> handler )
{
    SubInfo q;
    q.pattern     = pattern;
    q.reliability = reliability;
    q.transports  = transports;
    q.priority    = priority;
    q.deadline_ms = deadline_ms;
    auto lane     = pimpl_->exec.make_lane();
    std::uint64_t id =
        pimpl_->reg.add_local( pattern, q, std::move( handler ), lane );
    pimpl_->broadcast_sub( pattern, q );
    pimpl_->sync_registry_topics();  // 同机零配置自动建连数据源（DESIGN_OPT
                                     // §3.0）
    return id;
}

void CoreBackend::unregister_subscriber( std::uint64_t id,
                                         const std::string& pattern )
{
    // backend shutdown 后组件残留的注销调用 → 无害 no-op（mw shutdown
    // 顺序加固）。
    if ( !pimpl_->initialized.load() )
    {
        return;
    }
    pimpl_->reg.remove_local( id );
    pimpl_->broadcast_unsub( pattern );
    pimpl_->sync_registry_topics();
}

std::uint16_t CoreBackend::listen_port() const
{
    return pimpl_->tcp ? pimpl_->tcp->listen_port() : 0;
}

bool CoreBackend::has_remote_subscriber( const std::string& topic )
{
    return !pimpl_->reg.peers_matching( topic ).empty();
}

bool CoreBackend::has_remote_service( const std::string& service )
{
    auto& I = *pimpl_;
    std::lock_guard<std::mutex> lk( I.rpc_m );
    auto it = I.rpc_remote_svcs.find( service );
    return it != I.rpc_remote_svcs.end() && !it->second.empty();
}

std::unique_ptr<IBackendManager> create_core_backend( const Config& config )
{
    return std::make_unique<CoreBackend>( config );
}

}  // namespace yymw
