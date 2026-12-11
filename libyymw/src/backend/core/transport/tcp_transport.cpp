/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   TCP 传输实现：单事件循环（Poller）驱动网格建连、握手、
 * 非阻塞收发与心跳判死
 * @file    tcp_transport.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 线程模型（DESIGN §6.3 演进）：单事件循环线程替代原 accept 线程 +
 * 每连接读线程 + 临时拨号线程，线程数 O(1)。外部线程仅做：输出缓冲
 * 追加（pend 区）+ CAS 排队 flush + LoopOp 请求投递；全部 socket I/O
 * 收敛于循环线程。
 ************************************************************************/

#include "tcp_transport.h"

#include <algorithm>
#include <cerrno>
#include <utility>

#if defined( _WIN32 )
#include <winsock2.h>
#endif

#include "../../pal/pal_socket.h"
#include "../../pal/pal_time.h"
#include "../common.h"

namespace yymw {
namespace core {
namespace {

// 输出缓冲高水位基数：pend 区积压超过 max(基数, 单帧上限×2) 判发送缓冲溢出
constexpr std::size_t kHighWaterBase = 4u << 20;
constexpr std::int64_t kDialTimeoutMs = 1000;  // 非阻塞连接完成超时（对齐原阻塞拨号）
constexpr int kTickCapMs = 200;  // 兜底 tick 上限（等价原 readerLoop 轮询节奏）
constexpr int kMaxReadTurns = 64;  // 单轮可读事件 recv 预算（防单连接洪泛饿死）

std::string localEndpoint( const std::string& ip, std::uint16_t port )
{
    return "tcp/" + ( ip.empty() ? std::string( "0.0.0.0" ) : ip ) + ":"
           + std::to_string( port );
}

// UDP 通告端点：未绑定（port=0）时为空串（不通告）；ip 取监听地址，0.0.0.0
// 由上层用 TCP 连接远端 IP 兜底替换。DESIGN §6.2/§9.1。
std::string udpEndpointOf( const NodeContext& ctx )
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
std::string ipcEndpointOf( const NodeContext& ctx )
{
    if ( ctx.ipc_path.empty() )
    {
        return {};
    }
    return "ipc/" + ctx.ipc_path;
}

// 发送失败 errno → 掉线原因/错误码（DESIGN LINK_MONITOR §4.3 路径 C）。
void mapSendError( int err, std::string& reason, ErrorCode& code )
{
#if defined( _WIN32 )
    switch ( err )
    {
        case WSAENETDOWN :
        case WSAENETUNREACH :
        case WSAEHOSTUNREACH :
            reason = "link_down";
            code   = ErrorCode::TransportLinkDown;
            break;
        case WSAETIMEDOUT :
            reason = "keepalive_timeout";
            code   = ErrorCode::TransportHeartbeatTimeout;
            break;
        case WSAECONNRESET :
        case WSAECONNABORTED :
            reason = "disconnect";
            code   = ErrorCode::TransportDisconnected;
            break;
        default :
            reason = "disconnect";
            code   = ErrorCode::TransportSendFailed;
            break;
    }
#else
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
#endif
}

// 内核级 TCP keepalive（DESIGN LINK_MONITOR §4.3 路径 A）：参数由既有配置推导
// （keepalive_ms=0 且 peer_timeout_ms=0 → 不启用）。失败静默忽略——应用层心跳兜底。
void applyTcpKeepalive( const Config* cfg, int fd )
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
    pal::setTcpKeepalive( fd, idle_s, intvl_s, cnt_s );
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

void TcpTransport::setHandlers( FrameSink sink, PeerUp up, PeerDown down )
{
    sink_ = std::move( sink );
    up_   = std::move( up );
    down_ = std::move( down );
}

bool TcpTransport::startListen( const std::string& bind_ip,
                                 std::uint16_t port,
                                 std::uint16_t* actual )
{
    std::uint16_t got = 0;
    int fd            = pal::tcpListen( bind_ip, port, &got );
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
    ensureLoop();
    return true;
}

void TcpTransport::ensureLoop()
{
    std::lock_guard<std::mutex> lk( loop_m_ );
    if ( loop_thread_.joinable() || stop_.load() )
    {
        return;
    }
    // 配置缓存（一次性读取；兜底值与原实现一致）
    if ( ctx_.config != nullptr )
    {
        ka_ms_     = ctx_.config->net.keepalive_ms;
        pt_ms_     = ctx_.config->net.peer_timeout_ms;
        retry_ms_  = ctx_.config->net.connect_retry_ms;
        max_frame_ = ctx_.config->net.max_frame_bytes;
    }
    poller_ = pal::pollerCreate();
    if ( poller_ == nullptr )
    {
        YYMW_CORE_LOG( 1, "tcp poller create failed" );
        return;
    }
    if ( listen_fd_ >= 0 )
    {
        // 监听 fd 转非阻塞（accept 由事件循环驱动）
        pal::setNonblock( listen_fd_, true );
        if ( !pal::pollerAdd( poller_, listen_fd_, pal::kPollIn, nullptr ) )
        {
            YYMW_CORE_LOG( 1, "tcp poller add listen fd failed" );
        }
    }
    loop_thread_ = std::thread( &TcpTransport::loop, this );
}

void TcpTransport::loop()
{
    std::vector<pal::PollerEvent> evs( 64 );
    std::vector<TimerHeap::Callback> fired;
    fired.reserve( 16 );
    while ( !stop_.load() )
    {
        // 等待时长由最近到期定时器决定；空堆取兜底 tick 上限
        const int timeout = timers_.nextTimeoutMs( pal::nowMs(), kTickCapMs );
        const int n = pal::pollerWait( poller_,
                                       evs.data(),
                                       static_cast<int>( evs.size() ),
                                       timeout );
        for ( int i = 0; i < n; ++i )
        {
            const pal::PollerEvent& e = evs[ i ];
            if ( pal::pollerEventIsWake( e ) )
            {
                continue;  // 唤醒：flush 排空/请求队列由下方统一处理
            }
            if ( e.fd == listen_fd_ )
            {
                handleAccept();
                continue;
            }
            auto it = peer_by_fd_.find( e.fd );
            if ( it == peer_by_fd_.end() )
            {
                continue;  // 已在其他事件处理中被关闭
            }
            auto p = it->second;
            if ( ( e.events & ( pal::kPollErr | pal::kPollHup ) ) != 0 )
            {
                if ( p->connecting )
                {
                    dialFailed( p );
                }
                else
                {
                    dropPeerNow( p,
                                 "disconnect",
                                 ErrorCode::TransportDisconnected );
                }
                continue;
            }
            if ( ( e.events & pal::kPollOut ) != 0 && p->fd.load() >= 0 )
            {
                if ( p->connecting )
                {
                    // 非阻塞连接完成：SO_ERROR 判定成败
                    handleConnectDone( p );
                    continue;
                }
                flushOutput( p );  // 可写：续写输出缓冲
            }
            if ( ( e.events & pal::kPollIn ) != 0 && p->fd.load() >= 0 )
            {
                handleReadable( p );
            }
        }
        drainFlushList();
        processLoopOps();
        // 定时器先全部移出堆再执行：回调内可安全登记新定时器（拨号退避）
        fired.clear();
        timers_.expire( pal::nowMs(), fired );
        for ( auto& cb : fired )
        {
            cb();
        }
        tickPeers( pal::nowMs() );
    }
}

void TcpTransport::handleAccept()
{
    for ( ;; )
    {
        std::string ip;
        std::uint16_t port = 0;
        int fd             = pal::tcpAcceptOnce( listen_fd_, ip, port );
        if ( fd < 0 )
        {
            const int err = pal::lastNetError();
#if defined( _WIN32 )
            if ( err != WSAEWOULDBLOCK )
#else
            if ( err != EAGAIN && err != EWOULDBLOCK )
#endif
            {
                // 瞬时错误（如 fd 耗尽）：连续失败熔断休眠，防止忙转
                if ( ++accept_fails_ >= 16 )
                {
                    YYMW_CORE_LOG( 1,
                                   "tcp accept keeps failing (errno=%d),"
                                   " throttling",
                                   err );
                    pal::sleepMs( 10 );
                    accept_fails_ = 0;
                }
            }
            return;  // 暂无连接（EAGAIN）或本轮结束
        }
        accept_fails_ = 0;
        // accept 出的 socket 不继承 O_NONBLOCK（POSIX accept(2)），事件循环
        // 依赖非阻塞 I/O，必须显式转换
        pal::setNonblock( fd, true );
        auto p         = std::make_shared<Peer>();
        p->fd          = fd;
        p->remote_ip   = ip;
        p->remote_port = port;
        p->alive.store( true );
        if ( !pal::pollerAdd( poller_, fd, pal::kPollIn, p.get() ) )
        {
            pal::closeFd( fd );
            continue;
        }
        {
            std::lock_guard<std::mutex> lk( peers_m_ );
            all_peers_.push_back( p );
        }
        peer_by_fd_.emplace( fd, p );
        // 服务端同样主动发 HELLO，双方各自完成身份交换
        setupConnectedPeer( p );
    }
}

void TcpTransport::setupConnectedPeer( const std::shared_ptr<Peer>& p )
{
    applyTcpKeepalive( ctx_.config, p->fd.load() );
    const auto now = pal::nowMs();
    p->last_recv_ms.store( now );
    p->last_send_ms.store( now );
    // 拨号连接自 kPollOut 完成态切换为可读监听；accept 连接保持 kPollIn
    if ( p->want_out )
    {
        p->want_out = false;
    }
    pal::pollerMod( poller_, p->fd.load(), pal::kPollIn, p.get() );
    sendFrame( p, makeHello() );
    p->hello_sent = true;
}

void TcpTransport::handleReadable( const std::shared_ptr<Peer>& p )
{
    // 单轮读预算：限 recv 轮次，防单连接洪泛饿死其他 peer
    for ( int turns = 0; turns < kMaxReadTurns; ++turns )
    {
        const int r = pal::recvSomeNonblock( p->fd.load(), p->acc );
        if ( r < 0 )
        {
            // 对端关闭或连接错误
            dropPeerNow( p, "disconnect", ErrorCode::TransportDisconnected );
            return;
        }
        if ( r == 0 )
        {
            return;  // 内核缓冲暂空，等下一轮 kPollIn
        }
        p->last_recv_ms.store( pal::nowMs() );
        // 先消费本地累积缓冲（DESIGN §13.5），不足才继续 recv；
        // decodeFrame 的 consumed 为覆盖语义（本帧大小），逐帧解码即删
        for ( ;; )
        {
            if ( p->acc.size() < kFrameHeaderSize )
            {
                break;
            }
            Frame f;
            std::size_t consumed = 0;
            auto st = decodeFrame( p->acc.data(),
                                   p->acc.size(),
                                   max_frame_,
                                   f,
                                   consumed );
            if ( st == DecodeStatus::NeedMore )
            {
                break;
            }
            if ( st == DecodeStatus::Bad )
            {
                YYMW_CORE_LOG( 1, "corrupt frame from peer, closing" );
                dropPeerNow( p,
                             "disconnect",
                             ErrorCode::TransportFrameInvalid );
                return;
            }
            tcp_recv_.fetch_add( 1 );
            const bool alive = dispatchFrame( p, f );
            p->acc.erase( 0, consumed );
            if ( !alive )
            {
                return;  // §13.3 静默关闭或发送判死，连接已失效
            }
        }
        if ( p->acc.size() < kFrameHeaderSize )
        {
            return;  // 已消费干净，等下一轮
        }
    }
}

bool TcpTransport::dispatchFrame( const std::shared_ptr<Peer>& p,
                                   Frame& f )
{
    if ( f.type == MSG_HELLO )
    {
        HelloInfo hi;
        if ( decodeHello( f.payload, hi ) && !hi.uuid_hex.empty()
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
                    // 旧对端不发 system_id：缺省同 host_id（单机即单系统）
                    p->system_id =
                        hi.system_id.empty() ? hi.host_id : hi.system_id;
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
                    p->alive.store( false );
                }
            }
            if ( promote )
            {
                // 若本侧尚未发过 HELLO，补发一次（对端主动连我时）
                if ( !p->hello_sent )
                {
                    sendFrame( p, makeHello() );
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
                         p->ipc_endpoint,
                         p->system_id );
                }
            }
            else if ( !p->alive.load() )
            {
                // §13.3 重复连接静默关闭：无 down 回调（未登记）、无重拨，
                // 避免互拨场景下重复连接循环重建
                silentClose( p );
                return false;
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
            if ( !sendFrame( p, pong ) )
            {
                return false;  // flushOutput 失败已判死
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
    return true;
}

int TcpTransport::appendOutput( const std::shared_ptr<Peer>& p,
                                 const char* data,
                                 std::size_t len )
{
    if ( p->fd.load() < 0 )
    {
        return -1;
    }
    std::lock_guard<std::mutex> lk( p->send_m );
    // 高水位（DESIGN_OPT §3.6）：max(4MB, 单帧上限×2) 超限判发送缓冲溢出。
    // 仅计 pend 区积压（循环线程工作区独占访问，外部不可读）
    const std::size_t high =
        std::max<std::size_t>( kHighWaterBase, max_frame_ * 2 );
    if ( p->pend_buf.size() - p->pend_off + len > high )
    {
        return -2;
    }
    if ( p->pend_off > 0 && p->pend_off == p->pend_buf.size() )
    {
        // 已全部搬运：复位缓冲复用内存
        p->pend_buf.clear();
        p->pend_off = 0;
    }
    p->pend_buf.append( data, len );
    return 0;
}

void TcpTransport::drainPending( Peer& p )
{
    std::lock_guard<std::mutex> lk( p.send_m );
    if ( p.pend_off > 0 )
    {
        p.pend_buf.erase( 0, p.pend_off );
        p.pend_off = 0;
    }
    if ( p.pend_buf.empty() )
    {
        return;
    }
    p.out_buf.append( p.pend_buf );
    p.pend_buf.clear();
}

bool TcpTransport::flushOutput( const std::shared_ptr<Peer>& p )
{
    if ( p->connecting )
    {
        return true;  // 连接未完成，数据留在 pend 区待连接完成后写出
    }
    Peer* raw = p.get();
    drainPending( *raw );
    while ( raw->out_off < raw->out_buf.size() )
    {
        const char* data        = raw->out_buf.data() + raw->out_off;
        const std::size_t len   = raw->out_buf.size() - raw->out_off;
        std::size_t sent        = 0;
        int err                 = 0;
        if ( !pal::sendOnce( raw->fd.load(), data, len, &sent, &err ) )
        {
#if defined( _WIN32 )
            if ( err == WSAEWOULDBLOCK )
#else
            if ( err == EAGAIN || err == EWOULDBLOCK )
#endif
            {
                // 内核发送缓冲满：注册 kPollOut，待可写事件续写
                if ( !raw->want_out )
                {
                    raw->want_out = true;
                    pal::pollerMod( poller_,
                                    raw->fd.load(),
                                    pal::kPollIn | pal::kPollOut,
                                    raw );
                }
                return true;
            }
            // 发送失败即链路异常（DESIGN LINK_MONITOR §4.3 路径 C）：errno
            // 映射原因/错误码后判定掉线。拔线场景下内核 keepalive 探测失败
            // 后 send 以 ETIMEDOUT/ENETUNREACH 立即报错，不再"假成功"。
            std::string reason;
            ErrorCode code = ErrorCode::TransportSendFailed;
            mapSendError( err, reason, code );
            YYMW_CORE_LOG( 1,
                           "tcp send to %s failed (errno=%d), dropping: %s",
                           p->node_id.c_str(),
                           err,
                           reason.c_str() );
            dropPeerNow( p, reason, code );
            return false;
        }
        raw->out_off += sent;
        raw->last_send_ms.store( pal::nowMs() );
    }
    raw->out_buf.clear();
    raw->out_off = 0;
    if ( raw->want_out )
    {
        // 全部写出：回退仅监听可读
        raw->want_out = false;
        pal::pollerMod( poller_, raw->fd.load(), pal::kPollIn, raw );
    }
    return true;
}

bool TcpTransport::sendFrame( const std::shared_ptr<Peer>& p, const Frame& f )
{
    std::string bytes = encodeFrame( f );
    const int r = appendOutput( p, bytes.data(), bytes.size() );
    if ( r != 0 )
    {
        return false;
    }
    tcp_sent_.fetch_add( 1 );
    return flushOutput( p );
}

bool TcpTransport::sendToNode( const std::string& node_id,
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
    const int r = appendOutput( p, bytes.data(), bytes.size() );
    if ( r == -1 )
    {
        return false;
    }
    if ( r == -2 )
    {
        // 高水位：判发送缓冲溢出（对端消费不动/链路假死）
        YYMW_CORE_LOG( 1,
                       "tcp send buffer overflow to %s, dropping",
                       node_id.c_str() );
        enqueueClose( p,
                      "send_buffer_overflow",
                      ErrorCode::TransportSendFailed,
                      false,
                      false );
        return false;
    }
    tcp_sent_.fetch_add( 1 );
    queueFlush( p );
    return true;
}

void TcpTransport::queueFlush( const std::shared_ptr<Peer>& p )
{
    if ( p->flush_queued.exchange( true ) )
    {
        return;  // 已排队，事件循环会处理
    }
    {
        std::lock_guard<std::mutex> lk( flush_m_ );
        flush_list_.push_back( p );
    }
    if ( poller_ != nullptr )
    {
        pal::pollerWake( poller_ );
    }
}

void TcpTransport::drainFlushList()
{
    std::vector<std::shared_ptr<Peer>> batch;
    {
        std::lock_guard<std::mutex> lk( flush_m_ );
        batch.swap( flush_list_ );
    }
    for ( auto& p : batch )
    {
        // 先清排队标记再 flush：期间新入队的数据不会丢排队机会
        p->flush_queued.store( false );
        if ( p->fd.load() < 0 || !p->alive.load() )
        {
            continue;
        }
        flushOutput( p );
    }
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
        // 拨号在途去重（DESIGN_OPT §3.5）：同一目标已有拨号 → 忽略本次
        std::lock_guard<std::mutex> lk( targets_m_ );
        auto key = std::make_pair( ip, port );
        if ( connecting_.count( key ) != 0 )
        {
            return;
        }
        connecting_.insert( key );
    }
    ensureLoop();
    enqueueDial( ip, port, persistent );
}

void TcpTransport::enqueueDial( const std::string& ip,
                                 std::uint16_t port,
                                 bool persistent )
{
    {
        std::lock_guard<std::mutex> lk( ops_m_ );
        LoopOp op;
        op.kind       = LoopOp::Kind::Dial;
        op.ip         = ip;
        op.port       = port;
        op.persistent = persistent;
        pending_ops_.push_back( std::move( op ) );
    }
    if ( poller_ != nullptr )
    {
        pal::pollerWake( poller_ );
    }
}

void TcpTransport::enqueueClose( const std::shared_ptr<Peer>& p,
                                  const std::string& reason,
                                  ErrorCode code,
                                  bool deny,
                                  bool silent )
{
    if ( stop_.load() )
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lk( ops_m_ );
        LoopOp op;
        op.kind   = LoopOp::Kind::Close;
        op.p      = p;
        op.reason = reason;
        op.code   = code;
        op.deny   = deny;
        op.silent = silent;
        pending_ops_.push_back( std::move( op ) );
    }
    if ( poller_ != nullptr )
    {
        pal::pollerWake( poller_ );
    }
}

void TcpTransport::processLoopOps()
{
    std::vector<LoopOp> ops;
    {
        std::lock_guard<std::mutex> lk( ops_m_ );
        ops.swap( pending_ops_ );
    }
    for ( auto& op : ops )
    {
        if ( op.kind == LoopOp::Kind::Close )
        {
            const auto& p = op.p;
            if ( !p || p->fd.load() < 0 )
            {
                continue;  // 已被循环关闭
            }
            p->deny = op.deny;
            if ( op.silent )
            {
                silentClose( p );
            }
            else if ( p->connecting )
            {
                dialFailed( p );  // 在途拨号被外部关闭
            }
            else
            {
                dropPeerNow( p, op.reason, op.code );
            }
        }
        else
        {
            startDial( op.ip, op.port, op.persistent, 200,
                       pal::nowMs() + retry_ms_ );
        }
    }
}

void TcpTransport::startDial( const std::string& ip,
                               std::uint16_t port,
                               bool persistent,
                               std::uint32_t backoff,
                               std::int64_t deadline )
{
    if ( stop_.load() )
    {
        std::lock_guard<std::mutex> lk( targets_m_ );
        connecting_.erase( { ip, port } );
        return;
    }
    // 链路 down 暂停（DESIGN LINK_MONITOR §4.5）：定时重试自身直至 resume，
    // 避免恢复前空转连接尝试
    if ( dial_paused_.load() )
    {
        timers_.add( pal::nowMs() + backoff,
                     [ this, ip, port, persistent, backoff, deadline ]
                     { startDial( ip, port, persistent, backoff, deadline ); } );
        return;
    }
    int fd = pal::tcpStartConnect( ip, port );
    if ( fd < 0 )
    {
        retryOrGiveUpDial( ip, port, persistent, backoff, deadline );
        return;
    }
    auto p              = std::make_shared<Peer>();
    p->fd               = fd;
    p->remote_ip        = ip;
    p->remote_port      = port;
    p->outbound         = true;
    p->connecting       = true;
    p->dial_persistent  = persistent;
    p->dial_backoff_ms  = backoff;
    p->dial_deadline_ms = deadline;
    p->alive.store( true );
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        all_peers_.push_back( p );
    }
    peer_by_fd_.emplace( fd, p );
    if ( !pal::pollerAdd( poller_, fd, pal::kPollOut, p.get() ) )
    {
        // 注册失败（罕见）：按连接失败处理（先归零 fd 防 double-close）
        peer_by_fd_.erase( fd );
        p->fd.store( -1 );
        pal::closeFd( fd );
        removeFromRegistries( p );
        retryOrGiveUpDial( ip, port, persistent, backoff, deadline );
        return;
    }
    p->want_out = true;
    // 连接完成超时（对齐原阻塞拨号超时）：到期仍在连接中则判失败；
    // weak_ptr 弱持有，peer 被先行关闭时回调自动失效
    timers_.add( pal::nowMs() + kDialTimeoutMs,
                 [ this, wp = std::weak_ptr<Peer>( p ) ]
                 {
                     auto sp = wp.lock();
                     if ( sp && sp->connecting && sp->fd.load() >= 0 )
                     {
                         dialFailed( sp );
                     }
                 } );
}

void TcpTransport::handleConnectDone( const std::shared_ptr<Peer>& p )
{
    int err = 0;
    const int fd = p->fd.load();
    if ( !pal::socketError( fd, &err ) || err != 0 )
    {
        dialFailed( p );
        return;
    }
    p->connecting = false;
    {
        std::lock_guard<std::mutex> lk( targets_m_ );
        connecting_.erase( { p->remote_ip, p->remote_port } );
    }
    setupConnectedPeer( p );
}

void TcpTransport::dialFailed( const std::shared_ptr<Peer>& p )
{
    p->connecting = false;
    p->alive.store( false );
    int fd = p->fd.exchange( -1 );
    if ( fd >= 0 )
    {
        pal::pollerDel( poller_, fd );
        peer_by_fd_.erase( fd );
        pal::closeFd( fd );
    }
    removeFromRegistries( p );
    retryOrGiveUpDial( p->remote_ip,
                       p->remote_port,
                       p->dial_persistent,
                       p->dial_backoff_ms,
                       p->dial_deadline_ms );
}

void TcpTransport::retryOrGiveUpDial( const std::string& ip,
                                       std::uint16_t port,
                                       bool persistent,
                                       std::uint32_t backoff,
                                       std::int64_t deadline )
{
    // 持久目标不设重试上限（断线重连直至 shutdown）；普通目标按配置窗口放弃
    if ( !persistent && ( retry_ms_ == 0 || pal::nowMs() >= deadline ) )
    {
        YYMW_CORE_LOG( 1, "connect %s:%u give up", ip.c_str(), port );
        std::lock_guard<std::mutex> lk( targets_m_ );
        connecting_.erase( { ip, port } );
        return;
    }
    // 退避重试（200ms → 2s 封顶）：在途标记保持，重试期间新 connect 去重
    const std::uint32_t next = std::min<std::uint32_t>( backoff * 2, 2000 );
    timers_.add( pal::nowMs() + backoff,
                 [ this, ip, port, persistent, next, deadline ]
                 { startDial( ip, port, persistent, next, deadline ); } );
}

void TcpTransport::dropPeerNow( const std::shared_ptr<Peer>& p,
                                 const std::string& reason,
                                 ErrorCode code,
                                 bool silent )
{
    const bool was_counted = p->counted;
    p->alive.store( false );
    int fd = p->fd.exchange( -1 );
    if ( fd >= 0 )
    {
        pal::pollerDel( poller_, fd );
        peer_by_fd_.erase( fd );
        pal::shutdownFd( fd );
        pal::closeFd( fd );
    }
    if ( p->connecting )
    {
        std::lock_guard<std::mutex> lk( targets_m_ );
        connecting_.erase( { p->remote_ip, p->remote_port } );
    }
    removeFromRegistries( p );
    if ( was_counted && down_ && !silent )
    {
        down_( p->node_id, reason, code );
    }
    // 静态持久目标断线重连（DESIGN §6.2）：outbound 持久目标且非 ACL 拒绝 →
    // 带退避重新发起连接（直至 shutdown），重连后 HELLO 握手自动重放订阅/服务。
    // 先清理后重拨：on_peer_down 已摘除该节点全部状态，重连视为全新 peer。
    // 链路 down 暂停期间跳过（link-up 后 redialPersistent 统一重拨）。
    if ( !silent && !stop_.load() && !dial_paused_.load() && p->outbound
         && !p->deny && !p->connecting && p->remote_port != 0
         && isPersistentTarget( p->remote_ip, p->remote_port ) )
    {
        startDial( p->remote_ip,
                   p->remote_port,
                   true,
                   200,
                   pal::nowMs() + retry_ms_ );
    }
}

void TcpTransport::silentClose( const std::shared_ptr<Peer>& p )
{
    p->alive.store( false );
    int fd = p->fd.exchange( -1 );
    if ( fd >= 0 )
    {
        pal::pollerDel( poller_, fd );
        peer_by_fd_.erase( fd );
        pal::closeFd( fd );
    }
    removeFromRegistries( p );
}

void TcpTransport::removeFromRegistries( const std::shared_ptr<Peer>& p )
{
    std::lock_guard<std::mutex> lk( peers_m_ );
    if ( p->counted )
    {
        auto it = by_node_.find( p->node_id );
        if ( it != by_node_.end() && it->second == p )
        {
            by_node_.erase( it );
        }
    }
    all_peers_.erase( std::remove( all_peers_.begin(), all_peers_.end(), p ),
                      all_peers_.end() );
}

void TcpTransport::closeNode( const std::string& node_id )
{
    closeNodeImpl( node_id, true );
}

void TcpTransport::gracefulClose( const std::string& node_id )
{
    closeNodeImpl( node_id, false );
}

void TcpTransport::closeNodeImpl( const std::string& node_id, bool deny )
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
    if ( deny )
    {
        // ACL 拒绝：不参与静态重连，避免拒绝节点重拨循环
        enqueueClose( p, "acl_denied", ErrorCode::AclDenied, true, false );
    }
    else
    {
        // 对端发来 MSG_BYE 的优雅关闭：reason="bye" 上报
        enqueueClose( p, "bye", ErrorCode::TransportDisconnected, false, false );
    }
}

bool TcpTransport::isPersistentTarget( const std::string& ip,
                                         std::uint16_t port )
{
    std::lock_guard<std::mutex> lk( targets_m_ );
    return persistent_targets_.count( { ip, port } ) != 0;
}

void TcpTransport::setDialPaused( bool paused )
{
    dial_paused_.store( paused );
}

void TcpTransport::redialPersistent()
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

void TcpTransport::dropAll( const std::string& reason, ErrorCode code )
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
            enqueueClose( p, reason, code, false, false );
        }
    }
}

void TcpTransport::dropNode( const std::string& node_id,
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
    enqueueClose( p, reason, code, false, false );
}

void TcpTransport::tickPeers( std::uint64_t now )
{
    std::vector<std::shared_ptr<Peer>> snapshot;
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        snapshot = all_peers_;
    }
    for ( auto& p : snapshot )
    {
        // 应用层心跳（DESIGN LINK_MONITOR §4.3 路径 B）：仅对完成握手的连接
        // 生效；任意帧（心跳或数据）都算活性。与内核 keepalive（路径 A）互补。
        if ( p->node_id.empty() || !p->alive.load() || p->fd.load() < 0 )
        {
            continue;
        }
        if ( ka_ms_ > 0 && now - p->last_send_ms.load() >= ka_ms_ )
        {
            Frame ping;
            ping.type = MSG_PING;
            sendFrame( p, ping );
            if ( p->fd.load() < 0 )
            {
                continue;  // PING 写出失败已判死
            }
        }
        if ( pt_ms_ > 0 && now - p->last_recv_ms.load() >= pt_ms_ )
        {
            YYMW_CORE_LOG( 1,
                           "tcp peer %s silent %u ms > peer_timeout_ms,"
                           " dropping",
                           p->node_id.c_str(),
                           pt_ms_ );
            dropPeerNow( p,
                         "keepalive_timeout",
                         ErrorCode::TransportHeartbeatTimeout );
        }
    }
}

Frame TcpTransport::makeHello()
{
    Frame h;
    h.type    = MSG_HELLO;
    h.payload = encodeHello( ctx_.name,
                              ctx_.uuid_hex,
                              ctx_.host_id,
                              ctx_.caps,
                              localEndpoint( ctx_.listen_ip, listen_port_ ),
                              udpEndpointOf( ctx_ ),
                              ipcEndpointOf( ctx_ ),
                              ctx_.system_id );
    return h;
}

std::vector<std::string> TcpTransport::connectedNodes() const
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

bool TcpTransport::isNodeConnected( const std::string& node_id ) const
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
    // 唤醒事件循环退出后 join（循环退出前已按事件路径清理全部连接）
    if ( poller_ != nullptr )
    {
        pal::pollerWake( poller_ );
    }
    if ( loop_thread_.joinable() )
    {
        loop_thread_.join();
    }
    if ( poller_ != nullptr )
    {
        pal::pollerDestroy( poller_ );
        poller_ = nullptr;
    }
    if ( listen_fd_ >= 0 )
    {
        pal::shutdownFd( listen_fd_ );
        pal::closeFd( listen_fd_ );
        listen_fd_ = -1;
    }
    // 兜底：关闭残留 fd（正常路径循环已全部清理；仅处理竞态窗口遗漏）
    {
        std::lock_guard<std::mutex> lk( peers_m_ );
        for ( auto& p : all_peers_ )
        {
            int fd = p->fd.exchange( -1 );
            if ( fd >= 0 )
            {
                pal::closeFd( fd );
            }
        }
        by_node_.clear();
        all_peers_.clear();
    }
    timers_.clear();
}

}  // namespace core
}  // namespace yymw
