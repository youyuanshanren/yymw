/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   UDP 通告端点：未绑定（port=0）时为空串（不通告）；ip
 * 取监听地址，0.0.0.0
 * @file    tcp_transport.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "tcp_transport.h"

#include <algorithm>
#include <chrono>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

#include "../../pal/pal_socket.h"
#include "../../pal/pal_time.h"
#include "../common.h"

namespace yymw {
namespace core {
namespace {
std::string local_endpoint( const std::string& ip, std::uint16_t port )
{
    return "tcp/" + ( ip.empty() ? std::string( "0.0.0.0" ) : ip ) + ":"
           + std::to_string( port );
}

// UDP 通告端点：未绑定（port=0）时为空串（不通告）；ip 取监听地址，0.0.0.0
// 由上层用 TCP 连接远端 IP 兜底替换。DESIGN §6.2/§9.1。
std::string udp_endpoint_of( const NodeContext& ctx )
{
    if ( ctx.udp_port == 0 )
    {
        return {};
    }
    return "udp/"
           + ( ctx.listen_ip.empty() ? std::string( "0.0.0.0" )
                                     : ctx.listen_ip )
           + ":" + std::to_string( ctx.udp_port );
}

// UDS 通告端点：未启用（ipc_path 空）时为空串（不通告）。'@' 前缀 =
// 抽象套接字。
std::string ipc_endpoint_of( const NodeContext& ctx )
{
    if ( ctx.ipc_path.empty() )
    {
        return {};
    }
    return "ipc/" + ctx.ipc_path;
}

// 发送失败 errno → 掉线原因/错误码（DESIGN LINK_MONITOR §4.3 路径 C）。
void map_send_error( int err, std::string& reason, ErrorCode& code )
{
    switch ( err )
    {
        case ENETDOWN :
        case ENETUNREACH :
        case EHOSTUNREACH :
            reason = "link_down";
            code   = ErrorCode::TransportLinkDown;
            break;
        case ETIMEDOUT :
            reason = "keepalive_timeout";
            code   = ErrorCode::TransportHeartbeatTimeout;
            break;
        case ECONNRESET :
        case EPIPE :
        case ECONNREFUSED :
            reason = "disconnect";
            code   = ErrorCode::TransportDisconnected;
            break;
        default :
            reason = "disconnect";
            code   = ErrorCode::TransportSendFailed;
            break;
    }
}

// 内核级 TCP keepalive（DESIGN LINK_MONITOR §4.3 路径 A）：参数由既有配置推导
// （keepalive_ms=0 且 peer_timeout_ms=0 → 不启用）。失败静默忽略——应用层心跳兜底。
void apply_tcp_keepalive( const Config* cfg, int fd )
{
    if ( cfg == nullptr )
    {
        return;
    }
    const std::uint32_t ka = cfg->net.keepalive_ms;
    const std::uint32_t pt = cfg->net.peer_timeout_ms;
    if ( ka == 0 && pt == 0 )
    {
        return;
    }
    const int idle_s  = static_cast<int>( std::max<std::uint32_t>( ka / 1000, 1 ) );
    const int intvl_s = static_cast<int>( std::max<std::uint32_t>( ka / 1000, 1 ) );
    const int cnt_s =
        ( ka > 0 && pt > ka ) ? static_cast<int>( pt / ka ) : 5;
    pal::set_tcp_keepalive( fd, idle_s, intvl_s, cnt_s );
}
}  // namespace

TcpTransport::TcpTransport( NodeContext& ctx )
    : ctx_( ctx )
{
}

TcpTransport::~TcpTransport()
{
    shutdown();
}

void TcpTransport::set_handlers( FrameSink sink, PeerUp up, PeerDown down )
{
    sink_ = std::move( sink );
    up_   = std::move( up );
    down_ = std::move( down );
}

void TcpTransport::add_thread( std::thread t )
{
    std::lock_guard<std::mutex> lk( threads_m_ );
    if ( stop_.load() )
    {
        // shutdown 已开始（threads_ 可能已被 swap+join）：新线程不再托管，
        // 就地 join 等其退出（线程体均响应 stop_/fd 关闭），避免漏 join
        // terminate。
        if ( t.joinable() )
        {
            t.join();
        }
        return;
    }
    threads_.push_back( std::move( t ) );
}

bool TcpTransport::start_listen( const std::string& bind_ip,
                                 std::uint16_t port,
                                 std::uint16_t* actual )
{
    std::uint16_t got = 0;
    int fd            = pal::tcp_listen( bind_ip, port, &got );
    if ( fd < 0 )
    {
        YYMW_CORE_LOG( 1, "tcp listen %s:%u failed", bind_ip.c_str(), port );
        return false;
    }
    listen_fd_   = fd;
    listen_port_ = got;
    if ( actual )
    {
        *actual = got;
    }
    ctx_.tcp_port  = got;
    ctx_.listen_ip = bind_ip;
    accept_thread_ = std::thread( &TcpTransport::accept_loop, this );
    return true;
}

void TcpTransport::accept_loop()
{
    while ( !stop_.load() )
    {
        std::string ip;
        std::uint16_t port = 0;
        int fd             = pal::tcp_accept( listen_fd_, ip, port, 200 );
        if ( fd < 0 )
        {
            continue;
        }
        auto p         = std::make_shared<Peer>();
        p->fd          = fd;
        p->remote_ip   = ip;
        p->remote_port = port;
        p->alive.store( true );
        apply_tcp_keepalive( ctx_.config, fd );
        {
            std::lock_guard<std::mutex> lk( peers_m_ );
            all_peers_.push_back( p );
        }
        // 服务端也要主动发 HELLO，双方各自完成身份交换
        Frame h;
        h.type = MSG_HELLO;
        h.payload =
            encode_hello( ctx_.name,
                          ctx_.uuid_hex,
                          ctx_.host_id,
                          ctx_.caps,
                          local_endpoint( ctx_.listen_ip, listen_port_ ),
                          udp_endpoint_of( ctx_ ),
                          ipc_endpoint_of( ctx_ ) );
        p->hello_sent = send_frame( p, h );
        add_thread( std::thread( &TcpTransport::reader_loop, this, p ) );
    }
}

bool TcpTransport::is_persistent_target( const std::string& ip,
                                         std::uint16_t port )
{
    std::lock_guard<std::mutex> lk( targets_m_ );
    return persistent_targets_.count( { ip, port } ) != 0;
}

void TcpTransport::connect( const std::string& ip,
                            std::uint16_t port,
                            bool persistent )
{
    if ( stop_.load() )
    {
        return;
    }
    if ( persistent )
    {
        std::lock_guard<std::mutex> lk( targets_m_ );
        persistent_targets_.emplace( ip, port );
    }
    {
        // 拨号在途去重（DESIGN_OPT §3.5）：同一目标已有拨号线程 → 忽略本次
        std::lock_guard<std::mutex> lk( targets_m_ );
        auto key = std::make_pair( ip, port );
        if ( connecting_.count( key ) != 0 )
        {
            return;
        }
        connecting_.insert( key );
    }
    add_thread( std::thread(
        [ this, ip, port, persistent ]
        {
            ConnectingGuard guard {
                this, { ip, port }
            };
            const std::uint32_t retry_ms =
                ctx_.config ? ctx_.config->net.connect_retry_ms : 30000;
            auto deadline         = pal::now_ms() + retry_ms;
            std::uint32_t backoff = 200;
            while ( !stop_.load() )
            {
                // 链路 down 暂停（DESIGN LINK_MONITOR §4.5）：挂起拨号直至
                // resume（redial_persistent），避免恢复前空转连接尝试。
                if ( dial_paused_.load() )
                {
                    pal::sleep_ms( 200 );
                    continue;
                }
                int fd = pal::tcp_connect( ip, port, 1000 );
                if ( fd >= 0 )
                {
                    auto p         = std::make_shared<Peer>();
                    p->fd          = fd;
                    p->remote_ip   = ip;
                    p->remote_port = port;
                    p->outbound    = true;
                    p->alive.store( true );
                    apply_tcp_keepalive( ctx_.config, fd );
                    {
                        std::lock_guard<std::mutex> lk( peers_m_ );
                        all_peers_.push_back( p );
                    }
                    Frame h;
                    h.type    = MSG_HELLO;
                    h.payload = encode_hello(
                        ctx_.name,
                        ctx_.uuid_hex,
                        ctx_.host_id,
                        ctx_.caps,
                        local_endpoint( ctx_.listen_ip, listen_port_ ),
                        udp_endpoint_of( ctx_ ),
                        ipc_endpoint_of( ctx_ ) );
                    send_frame( p, h );
                    add_thread(
                        std::thread( &TcpTransport::reader_loop, this, p ) );
                    return;
                }
                // 持久目标不设重试上限（断线重连直至
                // shutdown）；普通目标按配置窗口放弃
                if ( !persistent
                     && ( retry_ms == 0 || pal::now_ms() >= deadline ) )
                {
                    YYMW_CORE_LOG(
                        1, "connect %s:%u give up", ip.c_str(), port );
                    return;
                }
                pal::sleep_ms( backoff );
                backoff = std::min<std::uint32_t>( backoff * 2, 2000 );
            }
        } ) );
}

bool TcpTransport::send_frame( std::shared_ptr<Peer>& p, const Frame& f )
{
    std::string bytes = encode_frame( f );
    std::lock_guard<std::mutex> lk( p->send_m );
    int fd = p->fd.load();
    if ( fd < 0 )
    {
        return false;
    }
    int err = 0;
    bool ok = pal::send_all( fd, bytes.data(), bytes.size(), &err );
    if ( ok )
    {
        tcp_sent_.fetch_add( 1 );
        p->last_send_ms.store( pal::now_ms() );
    }
    return ok;
}

bool TcpTransport::send_to_node( const std::string& node_id,
                                 const std::string& bytes )
{
    std::shared_ptr<Peer> p;
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        auto it = by_node_.find( node_id );
        if ( it == by_node_.end() || !it->second->alive.load() )
        {
            return false;
        }
        p = it->second;
    }
    std::lock_guard<std::mutex> slk( p->send_m );
    int fd = p->fd.load();
    if ( fd < 0 )
    {
        return false;
    }
    int err = 0;
    bool ok = pal::send_all( fd, bytes.data(), bytes.size(), &err );
    if ( ok )
    {
        tcp_sent_.fetch_add( 1 );
        p->last_send_ms.store( pal::now_ms() );
        return true;
    }
    // 发送失败即链路异常（DESIGN LINK_MONITOR §4.3 路径 C）：errno 映射
    // 原因/错误码后判定掉线。拔线场景下内核 keepalive 探测失败后 send 以
    // ETIMEDOUT/ENETUNREACH 立即报错，不再"假成功"。
    std::string reason;
    ErrorCode code = ErrorCode::TransportSendFailed;
    map_send_error( err, reason, code );
    YYMW_CORE_LOG( 1,
                   "tcp send to %s failed (errno=%d), dropping: %s",
                   node_id.c_str(),
                   err,
                   reason.c_str() );
    drop_peer( p, reason, code );
    return false;
}

void TcpTransport::reader_loop( std::shared_ptr<Peer> p )
{
    std::string acc;
    const std::size_t max_frame = ctx_.config ? ctx_.config->net.max_frame_bytes
                                              : ( 64u << 20 );
    // 应用层心跳（DESIGN LINK_MONITOR §4.3 路径 B）：keepalive_ms=0 关闭心跳；
    // peer_timeout_ms=0 关闭静默判死。均仅对完成握手的连接生效；任意帧
    // （心跳或数据）都算活性。与内核 keepalive（路径 A）互补。
    const std::uint32_t ka_ms =
        ctx_.config ? ctx_.config->net.keepalive_ms : 1000;
    const std::uint32_t pt_ms =
        ctx_.config ? ctx_.config->net.peer_timeout_ms : 5000;
    std::string reason = "disconnect";
    ErrorCode code     = ErrorCode::TransportDisconnected;
    bool corrupt       = false;
    bool send_failed   = false;
    p->last_recv_ms.store( pal::now_ms() );
    while ( !stop_.load() && p->alive.load() )
    {
        int r = pal::recv_some( p->fd.load(), acc, 200 );
        const std::uint64_t now = pal::now_ms();
        if ( r == 1 )
        {
            p->last_recv_ms.store( now );
            // 先消费本地累积缓冲（DESIGN §13.5），不足才继续 recv
            std::size_t consumed = 0;
            for ( ;; )
            {
                if ( acc.size() - consumed < kFrameHeaderSize )
                {
                    break;
                }
                Frame f;
                auto st = decode_frame( acc.data() + consumed,
                                        acc.size() - consumed,
                                        max_frame,
                                        f,
                                        consumed );
                if ( st == DecodeStatus::NeedMore )
                {
                    break;
                }
                if ( st == DecodeStatus::Bad )
                {
                    corrupt = true;
                    break;
                }
                tcp_recv_.fetch_add( 1 );
                if ( f.type == MSG_HELLO )
                {
                    HelloInfo hi;
                    if ( decode_hello( f.payload, hi ) && !hi.uuid_hex.empty()
                         && hi.uuid_hex != ctx_.uuid_hex )
                    {
                        bool promote = false;
                        {
                            std::lock_guard<std::mutex> lk( peers_m_ );
                            auto it = by_node_.find( hi.uuid_hex );
                            if ( it == by_node_.end() )
                            {
                                p->node_id              = hi.uuid_hex;
                                p->name                 = hi.name;
                                p->host_id              = hi.host_id;
                                p->caps                 = hi.caps;
                                p->udp_endpoint         = hi.udp_endpoint;
                                p->ipc_endpoint         = hi.ipc_endpoint;
                                p->counted              = true;
                                by_node_[ hi.uuid_hex ] = p;
                                promote                 = true;
                            }
                            else if ( it->second == p )
                            {
                                // 已登记，忽略重复 HELLO
                            }
                            else
                            {
                                // 已有到同一节点的其它连接：丢弃重复（§13.3）
                                promote = false;
                                p->alive.store( false );
                            }
                        }
                        if ( promote )
                        {
                            // 若本侧尚未发过 HELLO，补发一次（对端主动连我时）
                            if ( !p->hello_sent )
                            {
                                Frame h;
                                h.type    = MSG_HELLO;
                                h.payload = encode_hello(
                                    ctx_.name,
                                    ctx_.uuid_hex,
                                    ctx_.host_id,
                                    ctx_.caps,
                                    local_endpoint( ctx_.listen_ip,
                                                    listen_port_ ),
                                    udp_endpoint_of( ctx_ ),
                                    ipc_endpoint_of( ctx_ ) );
                                send_frame( p, h );
                                p->hello_sent = true;
                            }
                            if ( up_ )
                            {
                                up_( p->node_id,
                                     p->name,
                                     p->host_id,
                                     p->caps,
                                     hi.endpoint,
                                     p->remote_ip,
                                     p->udp_endpoint,
                                     p->ipc_endpoint );
                            }
                        }
                        else if ( !p->alive.load() )
                        {
                            int dead = p->fd.exchange( -1 );
                            if ( dead >= 0 )
                            {
                                pal::close_fd( dead );
                            }
                            return;
                        }
                    }
                }
                else if ( f.type == MSG_PING )
                {
                    // 心跳应答（握手后；PONG 发送失败视作连接异常）
                    if ( !p->node_id.empty() )
                    {
                        Frame pong;
                        pong.type = MSG_PONG;
                        if ( !send_frame( p, pong ) )
                        {
                            reason      = "disconnect";
                            send_failed = true;
                            break;
                        }
                    }
                }
                else if ( f.type == MSG_PONG )
                {
                    // 心跳应答帧：活性已由 last_recv_ms 体现，不上抛
                }
                else if ( !p->node_id.empty() && sink_ )
                {
                    sink_( p->node_id, f );
                }
                acc.erase( 0, consumed );
                consumed = 0;
            }
            if ( corrupt || send_failed )
            {
                if ( corrupt )
                {
                    YYMW_CORE_LOG( 1, "corrupt frame from peer, closing" );
                    reason = "disconnect";
                    code   = ErrorCode::TransportFrameInvalid;
                }
                break;
            }
        }
        else if ( r == 0 )
        {
            // 200ms 无数据：心跳与静默判死检查（仅握手完成的连接）
            if ( !p->node_id.empty() )
            {
                if ( ka_ms > 0
                     && now - p->last_send_ms.load() >= ka_ms )
                {
                    Frame ping;
                    ping.type = MSG_PING;
                    if ( !send_frame( p, ping ) )
                    {
                        reason      = "disconnect";
                        send_failed = true;
                        break;
                    }
                }
                if ( pt_ms > 0
                     && now - p->last_recv_ms.load() >= pt_ms )
                {
                    reason = "keepalive_timeout";
                    code   = ErrorCode::TransportHeartbeatTimeout;
                    YYMW_CORE_LOG( 1,
                                   "tcp peer %s silent %u ms > peer_timeout_ms,"
                                   " dropping",
                                   p->node_id.c_str(),
                                   pt_ms );
                    break;
                }
            }
            continue;
        }
        else
        {
            break;  // 连接关闭/错误
        }
    }
    drop_peer( p, reason, code );
}

void TcpTransport::on_established( std::shared_ptr<Peer> p )
{
    if ( up_ && p->counted )
    {
        up_( p->node_id,
             p->name,
             p->host_id,
             p->caps,
             local_endpoint( "0.0.0.0", listen_port_ ),
             p->remote_ip,
             p->udp_endpoint,
             p->ipc_endpoint );
    }
}

void TcpTransport::close_node( const std::string& node_id )
{
    close_node_impl( node_id, true );
}

void TcpTransport::graceful_close( const std::string& node_id )
{
    close_node_impl( node_id, false );
}

void TcpTransport::close_node_impl( const std::string& node_id, bool deny )
{
    std::shared_ptr<Peer> p;
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        auto it = by_node_.find( node_id );
        if ( it == by_node_.end() )
        {
            return;
        }
        p = it->second;
    }
    // 置 alive=false 让 reader 线程退出，随后关闭 fd 并摘除登记
    p->alive.store( false );
    p->deny = deny;  // ACL 拒绝：不参与静态重连，避免拒绝节点重拨循环
    if ( deny )
    {
        drop_peer( p, "acl_denied", ErrorCode::AclDenied );
    }
    else
    {
        // 对端发来 MSG_BYE 的优雅关闭：reason="bye" 上报
        drop_peer( p, "bye", ErrorCode::TransportDisconnected );
    }
}

void TcpTransport::drop_peer( const std::shared_ptr<Peer>& p,
                              const std::string& reason,
                              ErrorCode code )
{
    bool was_counted = p->counted;
    p->alive.store( false );
    int fd = p->fd.exchange( -1 );
    if ( fd >= 0 )
    {
        ::shutdown( fd, SHUT_RDWR );
        pal::close_fd( fd );
    }
    if ( was_counted )
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        auto it = by_node_.find( p->node_id );
        if ( it != by_node_.end() && it->second == p )
        {
            by_node_.erase( it );
        }
    }
    if ( was_counted && down_ )
    {
        down_( p->node_id, reason, code );
    }
    // 静态持久目标断线重连（DESIGN §6.2）：outbound 持久目标且非 ACL 拒绝 →
    // 带退避重新发起连接（直至 shutdown），重连后 HELLO 握手自动重放订阅/服务。
    // 先清理后重拨：on_peer_down 已摘除该节点全部状态，重连视为全新 peer。
    // 链路 down 暂停期间跳过（link-up 后 redial_persistent 统一重拨）。
    if ( !stop_.load() && !dial_paused_.load() && p->outbound && !p->deny
         && p->remote_port != 0
         && is_persistent_target( p->remote_ip, p->remote_port ) )
    {
        connect( p->remote_ip, p->remote_port, true );
    }
}

void TcpTransport::set_dial_paused( bool paused )
{
    dial_paused_.store( paused );
}

void TcpTransport::redial_persistent()
{
    std::vector<std::pair<std::string, std::uint16_t>> targets;
    {
        std::lock_guard<std::mutex> lk( targets_m_ );
        targets.assign( persistent_targets_.begin(), persistent_targets_.end() );
    }
    for ( auto& t : targets )
    {
        // 已有到该目标的存活连接则跳过（避免重复连接；重复连接由 §13.3 去重兜底）
        bool alive_dup = false;
        {
            std::lock_guard<std::mutex> lk( peers_m_ );
            for ( auto& kv : by_node_ )
            {
                if ( kv.second->alive.load()
                     && kv.second->outbound
                     && kv.second->remote_ip == t.first
                     && kv.second->remote_port == t.second )
                {
                    alive_dup = true;
                    break;
                }
            }
        }
        if ( !alive_dup )
        {
            connect( t.first, t.second, true );
        }
    }
}

void TcpTransport::drop_all( const std::string& reason, ErrorCode code )
{
    std::vector<std::shared_ptr<Peer>> snapshot;
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        snapshot = all_peers_;
    }
    for ( auto& p : snapshot )
    {
        if ( p->alive.load() )
        {
            drop_peer( p, reason, code );
        }
    }
}

void TcpTransport::drop_node( const std::string& node_id,
                              const std::string& reason,
                              ErrorCode code )
{
    std::shared_ptr<Peer> p;
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        auto it = by_node_.find( node_id );
        if ( it == by_node_.end() )
        {
            return;
        }
        p = it->second;
    }
    p->alive.store( false );
    drop_peer( p, reason, code );
}

std::vector<std::string> TcpTransport::connected_nodes() const
{
    std::lock_guard<std::mutex> lk( peers_m_ );
    std::vector<std::string> out;
    out.reserve( by_node_.size() );
    for ( auto& kv : by_node_ )
    {
        if ( kv.second->alive.load() )
        {
            out.push_back( kv.first );
        }
    }
    return out;
}

bool TcpTransport::is_node_connected( const std::string& node_id ) const
{
    std::lock_guard<std::mutex> lk( peers_m_ );
    auto it = by_node_.find( node_id );
    return it != by_node_.end() && it->second->alive.load();
}

void TcpTransport::shutdown()
{
    if ( stop_.exchange( true ) )
    {
        return;
    }
    if ( listen_fd_ >= 0 )
    {
        ::shutdown( listen_fd_, SHUT_RDWR );
        pal::close_fd( listen_fd_ );
    }
    // 关闭所有连接 fd，唤醒阻塞在 poll/recv 的 reader 线程
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        for ( auto& p : all_peers_ )
        {
            p->alive.store( false );
            int fd = p->fd.exchange( -1 );
            if ( fd >= 0 )
            {
                ::shutdown( fd, SHUT_RDWR );
                pal::close_fd( fd );
            }
        }
    }
    if ( accept_thread_.joinable() )
    {
        accept_thread_.join();
    }
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lk( threads_m_ );
        to_join.swap( threads_ );
    }
    for ( auto& t : to_join )
    {
        if ( t.joinable() )
        {
            t.join();
        }
    }
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        by_node_.clear();
        all_peers_.clear();
    }
}

}  // namespace core
}  // namespace yymw
