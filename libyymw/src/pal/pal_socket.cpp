/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   构造 AF_UNIX 地址。'@' 开头 = Linux
 * 抽象命名空间套接字（无文件系统权限问题，
 * @file    pal_socket.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "pal_socket.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#if defined( _WIN32 )
// Windows 分支的实现用到 socket/select/ioctlsocket 等，必须在文件顶部
// 按全局作用域包含：放到下方 #else 段会落进 namespace yymw::pal 里，
// 导致 ::socket 这类全局调用找不到声明。
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace yymw {
namespace pal {

#if !defined( _WIN32 )
namespace {
bool fillAddr( const std::string& ip, std::uint16_t port, sockaddr_in& sa )
{
    std::memset( &sa, 0, sizeof( sa ) );
    sa.sin_family = AF_INET;
    sa.sin_port   = htons( port );
    if ( ip.empty() || ip == "*" || ip == "0.0.0.0" )
    {
        sa.sin_addr.s_addr = htonl( INADDR_ANY );
        return true;
    }
    return inet_pton( AF_INET, ip.c_str(), &sa.sin_addr ) == 1;
}

std::string ipToString( const in_addr& a )
{
    char b[ INET_ADDRSTRLEN ] = { 0 };
    inet_ntop( AF_INET, &a, b, sizeof( b ) );
    return b;
}
}  // namespace

void closeFd( int& fd )
{
    if ( fd >= 0 )
    {
        ::close( fd );
        fd = -1;
    }
}

void shutdownFd( int fd )
{
    if ( fd >= 0 )
    {
        ::shutdown( fd, SHUT_RDWR );
    }
}

int lastNetError()
{
    return errno;
}

bool ensureWinsock()
{
    return true;
}

bool socketError( int fd, int* err )
{
    if ( err == nullptr )
    {
        return false;
    }
    *err     = 0;
    socklen_t sl = sizeof( *err );
    if ( ::getsockopt( fd, SOL_SOCKET, SO_ERROR, (char*)err, &sl ) != 0 )
    {
        *err = errno;
        return false;
    }
    return true;
}

bool setNonblock( int fd, bool on )
{
    int fl = fcntl( fd, F_GETFL, 0 );
    if ( fl < 0 )
    {
        return false;
    }
    if ( on )
    {
        fl |= O_NONBLOCK;
    }
    else
    {
        fl &= ~O_NONBLOCK;
    }
    return fcntl( fd, F_SETFL, fl ) == 0;
}

bool setTcpNodelay( int fd )
{
    int on = 1;
    return setsockopt( fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof( on ) ) == 0;
}

bool setRecvBuffer( int fd, std::uint32_t bytes )
{
    int v = static_cast<int>( bytes );
    return setsockopt( fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof( v ) ) == 0;
}

bool setSendBuffer( int fd, std::uint32_t bytes )
{
    int v = static_cast<int>( bytes );
    return setsockopt( fd, SOL_SOCKET, SO_SNDBUF, &v, sizeof( v ) ) == 0;
}

int tcpListen( const std::string& bind_ip,
                std::uint16_t port,
                std::uint16_t* actual_port )
{
    int fd = ::socket( AF_INET, SOCK_STREAM, 0 );
    if ( fd < 0 )
    {
        return -1;
    }
    int on = 1;
    setsockopt( fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof( on ) );
    sockaddr_in sa;
    if ( !fillAddr( bind_ip, port, sa )
         || bind( fd, (sockaddr*)&sa, sizeof( sa ) ) < 0 )
    {
        closeFd( fd );
        return -1;
    }
    if ( listen( fd, 128 ) < 0 )
    {
        closeFd( fd );
        return -1;
    }
    if ( actual_port )
    {
        socklen_t sl = sizeof( sa );
        if ( getsockname( fd, (sockaddr*)&sa, &sl ) == 0 )
        {
            *actual_port = ntohs( sa.sin_port );
        }
    }
    return fd;
}

int tcpAccept( int lfd,
                std::string& peer_ip,
                std::uint16_t& peer_port,
                int timeout_ms )
{
    pollfd p { lfd, POLLIN, 0 };
    int r = ::poll( &p, 1, timeout_ms );
    if ( r <= 0 )
    {
        return -1;
    }
    return tcpAcceptOnce( lfd, peer_ip, peer_port );
}

int tcpAcceptOnce( int lfd, std::string& peer_ip, std::uint16_t& peer_port )
{
    sockaddr_in sa;
    socklen_t sl = sizeof( sa );
    int cfd      = ::accept( lfd, (sockaddr*)&sa, &sl );
    if ( cfd < 0 )
    {
        return -1;
    }
    peer_ip   = ipToString( sa.sin_addr );
    peer_port = ntohs( sa.sin_port );
    setTcpNodelay( cfd );
    return cfd;
}

int tcpStartConnect( const std::string& ip, std::uint16_t port )
{
    int fd = ::socket( AF_INET, SOCK_STREAM, 0 );
    if ( fd < 0 )
    {
        return -1;
    }
    sockaddr_in sa;
    if ( !fillAddr( ip, port, sa ) )
    {
        closeFd( fd );
        return -1;
    }
    if ( !setNonblock( fd, true ) )
    {
        closeFd( fd );
        return -1;
    }
    if ( ::connect( fd, (sockaddr*)&sa, sizeof( sa ) ) == 0 )
    {
        return fd;  // 本机连接立即完成（如 127.0.0.1）
    }
    if ( errno == EINPROGRESS )
    {
        return fd;  // 连接进行中，由事件循环 kPollOut + SO_ERROR 判定
    }
    closeFd( fd );
    return -1;
}

int tcpConnect( const std::string& ip, std::uint16_t port, int timeout_ms )
{
    int fd = ::socket( AF_INET, SOCK_STREAM, 0 );
    if ( fd < 0 )
    {
        return -1;
    }
    sockaddr_in sa;
    if ( !fillAddr( ip, port, sa ) )
    {
        closeFd( fd );
        return -1;
    }
    setNonblock( fd, true );
    int rc = ::connect( fd, (sockaddr*)&sa, sizeof( sa ) );
    if ( rc < 0 )
    {
        if ( errno == EINPROGRESS )
        {
            pollfd p { fd, POLLOUT, 0 };
            int r = ::poll( &p, 1, timeout_ms );
            if ( r <= 0 )
            {
                closeFd( fd );
                return -1;
            }
            int err      = 0;
            socklen_t el = sizeof( err );
            getsockopt( fd, SOL_SOCKET, SO_ERROR, &err, &el );
            if ( err != 0 )
            {
                closeFd( fd );
                return -1;
            }
        }
        else
        {
            closeFd( fd );
            return -1;
        }
    }
    setNonblock( fd, false );
    setTcpNodelay( fd );
    return fd;
}

bool sendAll( int fd, const void* buf, std::size_t len )
{
    const char* p   = static_cast<const char*>( buf );
    std::size_t off = 0;
    while ( off < len )
    {
        ssize_t n = ::send( fd, p + off, len - off, MSG_NOSIGNAL );
        if ( n < 0 )
        {
            if ( errno == EINTR )
            {
                continue;
            }
            return false;
        }
        if ( n == 0 )
        {
            return false;
        }
        off += static_cast<std::size_t>( n );
    }
    return true;
}

int recvSome( int fd, std::string& acc, int timeout_ms )
{
    pollfd p { fd, POLLIN, 0 };
    int r = ::poll( &p, 1, timeout_ms );
    if ( r == 0 )
    {
        return 0;
    }
    if ( r < 0 )
    {
        return ( errno == EINTR ) ? 0 : -1;
    }
    return recvSomeNonblock( fd, acc );
}

int recvSomeNonblock( int fd, std::string& acc )
{
    char tmp[ 65536 ];
    ssize_t n = ::recv( fd, tmp, sizeof( tmp ), 0 );
    if ( n > 0 )
    {
        acc.append( tmp, static_cast<std::size_t>( n ) );
        return 1;
    }
    if ( n == 0 )
    {
        return -1;  // 对端关闭
    }
    if ( errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR )
    {
        return 0;
    }
    return -1;
}

bool sendOnce( int fd,
                const void* buf,
                std::size_t len,
                std::size_t* sent,
                int* err )
{
    ssize_t n = ::send( fd, buf, len, MSG_NOSIGNAL );
    if ( n >= 0 )
    {
        if ( sent )
        {
            *sent = static_cast<std::size_t>( n );
        }
        if ( err )
        {
            *err = 0;
        }
        return true;
    }
    if ( sent )
    {
        *sent = 0;
    }
    if ( err )
    {
        *err = errno;
    }
    return false;
}

int udpOpen( const std::string& bind_ip,
              std::uint16_t port,
              bool reuse,
              std::uint16_t* actual )
{
    int fd = ::socket( AF_INET, SOCK_DGRAM, 0 );
    if ( fd < 0 )
    {
        return -1;
    }
    if ( reuse )
    {
        int on = 1;
        setsockopt( fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof( on ) );
    }
    sockaddr_in sa;
    if ( !fillAddr( bind_ip, port, sa )
         || bind( fd, (sockaddr*)&sa, sizeof( sa ) ) < 0 )
    {
        closeFd( fd );
        return -1;
    }
    if ( actual )
    {
        socklen_t sl = sizeof( sa );
        getsockname( fd, (sockaddr*)&sa, &sl );
        *actual = ntohs( sa.sin_port );
    }
    return fd;
}

bool udpSendto( int fd,
                 const std::string& ip,
                 std::uint16_t port,
                 const void* buf,
                 std::size_t len )
{
    sockaddr_in sa;
    if ( !fillAddr( ip, port, sa ) )
    {
        return false;
    }
    ssize_t n =
        ::sendto( fd, buf, len, MSG_NOSIGNAL, (sockaddr*)&sa, sizeof( sa ) );
    return n == static_cast<ssize_t>( len );
}

int udpRecvfrom( int fd,
                  void* buf,
                  std::size_t buflen,
                  std::string& ip,
                  std::uint16_t& port,
                  int timeout_ms )
{
    pollfd p { fd, POLLIN, 0 };
    int r = ::poll( &p, 1, timeout_ms );
    if ( r <= 0 )
    {
        return 0;
    }
    sockaddr_in sa;
    socklen_t sl = sizeof( sa );
    ssize_t n    = ::recvfrom( fd, buf, buflen, 0, (sockaddr*)&sa, &sl );
    if ( n < 0 )
    {
        return ( errno == EAGAIN || errno == EINTR ) ? 0 : -1;
    }
    ip   = ipToString( sa.sin_addr );
    port = ntohs( sa.sin_port );
    return static_cast<int>( n );
}

int udpJoinMulticast( std::uint16_t port,
                        const std::string& group,
                        const std::string& itf_ip,
                        std::uint16_t* actual )
{
    int fd = udpOpen( "0.0.0.0", port, true, actual );
    if ( fd < 0 )
    {
        return -1;
    }
    int loop = 1;
    setsockopt( fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof( loop ) );
    if ( !itf_ip.empty() )
    {
        sockaddr_in sa;
        if ( fillAddr( itf_ip, 0, sa ) )
        {
            setsockopt( fd,
                        IPPROTO_IP,
                        IP_MULTICAST_IF,
                        &sa.sin_addr,
                        sizeof( sa.sin_addr ) );
        }
    }
    ip_mreq mreq;
    std::memset( &mreq, 0, sizeof( mreq ) );
    if ( inet_pton( AF_INET, group.c_str(), &mreq.imr_multiaddr ) != 1 )
    {
        closeFd( fd );
        return -1;
    }
    if ( !itf_ip.empty()
         && inet_pton( AF_INET, itf_ip.c_str(), &mreq.imr_interface ) != 1 )
    {
        mreq.imr_interface.s_addr = htonl( INADDR_ANY );
    }
    else if ( itf_ip.empty() )
    {
        mreq.imr_interface.s_addr = htonl( INADDR_ANY );
    }
    if ( setsockopt( fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof( mreq ) )
         < 0 )
    {
        closeFd( fd );
        return -1;
    }
    return fd;
}

bool udpSetMulticastOut( int fd, const std::string& itf_ip, bool loop )
{
    int l = loop ? 1 : 0;
    setsockopt( fd, IPPROTO_IP, IP_MULTICAST_LOOP, &l, sizeof( l ) );
    if ( !itf_ip.empty() )
    {
        sockaddr_in sa;
        if ( fillAddr( itf_ip, 0, sa ) )
        {
            return setsockopt( fd,
                               IPPROTO_IP,
                               IP_MULTICAST_IF,
                               &sa.sin_addr,
                               sizeof( sa.sin_addr ) )
                   == 0;
        }
    }
    return true;
}

bool udpEnableBroadcast( int fd )
{
    int on = 1;
    return setsockopt( fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof( on ) ) == 0;
}

namespace {
// 构造 AF_UNIX 地址。'@' 开头 = Linux 抽象命名空间套接字（无文件系统权限问题，
// 适合 Android 跨 uid 场景）；此时地址长度按名字精确计算（抽象名长度敏感）。
// 返回 false 表示路径非法；out_len 回填 bind/sendto 应使用的地址长度。
bool fillUn( sockaddr_un& sa,
              const std::string& path,
              socklen_t* out_len = nullptr )
{
    if ( path.empty() || path.size() >= sizeof( sa.sun_path ) )
    {
        return false;
    }
    std::memset( &sa, 0, sizeof( sa ) );
    sa.sun_family = AF_UNIX;
    if ( path[ 0 ] == '@' )
    {
        std::memcpy( sa.sun_path, path.c_str() + 1, path.size() - 1 );
        if ( out_len )
        {
            *out_len = static_cast<socklen_t>( offsetof( sockaddr_un, sun_path )
                                               + path.size() );
        }
        return true;
    }
    std::memcpy( sa.sun_path, path.c_str(), path.size() );
    if ( out_len )
    {
        *out_len = static_cast<socklen_t>( sizeof( sa ) );
    }
    return true;
}
}  // namespace

int ipcBind( const std::string& path )
{
    int fd = ::socket( AF_UNIX, SOCK_DGRAM, 0 );
    if ( fd < 0 )
    {
        return -1;
    }
    sockaddr_un sa;
    socklen_t sl = 0;
    if ( !fillUn( sa, path, &sl ) )
    {
        closeFd( fd );
        return -1;
    }
    if ( path[ 0 ] != '@' )
    {
        ::unlink( path.c_str() );  // 清理残留套接字文件（抽象套接字无需）
    }
    if ( ::bind( fd, (sockaddr*)&sa, sl ) < 0 )
    {
        closeFd( fd );
        return -1;
    }
    return fd;
}

int ipcBindAuto( std::string& actual_path )
{
    // 目录优先级：YYMW_IPC_DIR 环境变量 → Android 默认抽象套接字（无 /tmp
    // 可写， 且规避跨 uid 目录权限）→ 桌面 /tmp。
    static std::uint32_t seq = 0;
    std::string path;
    const char* env = ::getenv( "YYMW_IPC_DIR" );
#if defined( __ANDROID__ )
    const bool use_abstract = !env || !*env;
#else
    const bool use_abstract = false;
#endif
    if ( use_abstract )
    {
        path = "@yymw_ipc_" + std::to_string( static_cast<int>( ::getpid() ) )
               + "_" + std::to_string( seq++ );
    }
    else if ( env && *env )
    {
        path = std::string( env ) + "/yymw_ipc_"
               + std::to_string( static_cast<int>( ::getpid() ) ) + "_"
               + std::to_string( seq++ );
    }
    else
    {
        char tmpl[ 64 ];
        std::snprintf( tmpl,
                       sizeof( tmpl ),
                       "/tmp/yymw_ipc_%d_%u",
                       static_cast<int>( ::getpid() ),
                       seq++ );
        path = tmpl;
    }
    int fd = ipcBind( path );
    if ( fd >= 0 )
    {
        actual_path = path;
    }
    return fd;
}

bool ipcSendto( int fd,
                 const std::string& path,
                 const void* buf,
                 std::size_t len )
{
    sockaddr_un sa;
    socklen_t sl = 0;
    if ( !fillUn( sa, path, &sl ) )
    {
        return false;
    }
    ssize_t n = ::sendto( fd, buf, len, MSG_NOSIGNAL, (sockaddr*)&sa, sl );
    return n == static_cast<ssize_t>( len );
}

int ipcRecvfrom( int fd,
                  void* buf,
                  std::size_t buflen,
                  std::string& from_path,
                  int timeout_ms )
{
    pollfd p { fd, POLLIN, 0 };
    int r = ::poll( &p, 1, timeout_ms );
    if ( r <= 0 )
    {
        return 0;
    }
    sockaddr_un sa;
    socklen_t sl = sizeof( sa );
    ssize_t n    = ::recvfrom( fd, buf, buflen, 0, (sockaddr*)&sa, &sl );
    if ( n < 0 )
    {
        return ( errno == EAGAIN || errno == EINTR ) ? 0 : -1;
    }
    if ( sa.sun_family == AF_UNIX )
    {
        const socklen_t base =
            static_cast<socklen_t>( offsetof( sockaddr_un, sun_path ) );
        if ( sl > base && sa.sun_path[ 0 ] == '\0' )
        {
            // 抽象命名空间：首字节 NUL，名字自 sun_path[1] 起（还原为 '@'
            // 前缀形式）
            from_path.assign( "@" );
            from_path.append( sa.sun_path + 1, sl - base - 1 );
        }
        else
        {
            from_path = std::string( sa.sun_path );
        }
    }
    else
    {
        from_path.clear();
    }
    return static_cast<int>( n );
}

bool sendAll( int fd, const void* buf, std::size_t len, int* err )
{
    const char* p   = static_cast<const char*>( buf );
    std::size_t off = 0;
    while ( off < len )
    {
        ssize_t n = ::send( fd, p + off, len - off, MSG_NOSIGNAL );
        if ( n < 0 )
        {
            if ( errno == EINTR )
            {
                continue;
            }
            if ( err )
            {
                *err = errno;
            }
            return false;
        }
        if ( n == 0 )
        {
            if ( err )
            {
                *err = EIO;
            }
            return false;
        }
        off += static_cast<std::size_t>( n );
    }
    return true;
}

// TCP keepalive（内核级探活，DESIGN LINK_MONITOR §4.3 路径 A）：idle 秒空闲后
// 以 intvl 秒间隔探 cnt 次，全部失败即断开（send/recv 返回 ETIMEDOUT）。
// Android/QNX 内核均支持 TCP_KEEP*；不支持时静默返回 false（降级为应用层心跳）。
bool setTcpKeepalive( int fd, int idle_s, int intvl_s, int cnt_s )
{
    int on = 1;
    if ( ::setsockopt( fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof( on ) ) != 0 )
    {
        return false;
    }
#if defined( TCP_KEEPIDLE ) && defined( TCP_KEEPINTVL ) && defined( TCP_KEEPCNT )
    if ( idle_s > 0
         && ::setsockopt(
             fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle_s, sizeof( idle_s ) ) != 0 )
    {
        return false;
    }
    if ( intvl_s > 0
         && ::setsockopt(
             fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl_s, sizeof( intvl_s ) )
                != 0 )
    {
        return false;
    }
    if ( cnt_s > 0
         && ::setsockopt(
             fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt_s, sizeof( cnt_s ) ) != 0 )
    {
        return false;
    }
    return true;
#else
    (void)idle_s;
    (void)intvl_s;
    (void)cnt_s;
    return false;
#endif
}

// ---- 网络链路状态（DESIGN LINK_MONITOR §4.1）：getifaddrs 聚合每网卡
// IFF_UP/IFF_RUNNING 与首个 IPv4 地址；Linux/Android/QNX 同构可用。----
bool listIfaceStates( std::vector<IfaceState>& out )
{
    out.clear();
    ifaddrs* head = nullptr;
    if ( ::getifaddrs( &head ) != 0 || head == nullptr )
    {
        return false;
    }
    // 按网卡名聚合：flags 取"任一地址视图为 up/running"，IPv4 地址取首个。
    std::unordered_map<std::string, IfaceState> merged;
    std::vector<std::string> order;
    for ( ifaddrs* it = head; it != nullptr; it = it->ifa_next )
    {
        if ( it->ifa_name == nullptr || it->ifa_addr == nullptr )
        {
            continue;
        }
        auto [ ins, inserted ] =
            merged.try_emplace( it->ifa_name, IfaceState {} );
        if ( inserted )
        {
            order.push_back( it->ifa_name );
        }
        ins->second.name    = it->ifa_name;
        ins->second.up      = ins->second.up || ( it->ifa_flags & IFF_UP ) != 0;
        ins->second.running = ins->second.running
                              || ( it->ifa_flags & IFF_RUNNING ) != 0;
        ins->second.loopback = ins->second.loopback
                               || ( it->ifa_flags & IFF_LOOPBACK ) != 0;
        if ( ins->second.ipv4.empty()
             && it->ifa_addr->sa_family == AF_INET )
        {
            char buf[ INET_ADDRSTRLEN ] = { 0 };
            auto* sin = (sockaddr_in*)it->ifa_addr;
            if ( ::inet_ntop( AF_INET,
                              &sin->sin_addr,
                              buf,
                              sizeof( buf ) ) != nullptr )
            {
                ins->second.ipv4 = buf;
            }
        }
    }
    freeifaddrs( head );
    out.reserve( order.size() );
    for ( auto& n : order )
    {
        out.push_back( merged[ n ] );
    }
    return true;
}

// 默认路由（Linux/Android：/proc/net/route；QNX 无该文件 → 返回 false，
// NetworkInformation 降级为无默认路由信息）。
bool defaultRoute( std::string& iface, std::string& gateway )
{
    iface.clear();
    gateway.clear();
    std::FILE* f = std::fopen( "/proc/net/route", "r" );
    if ( f == nullptr )
    {
        return false;
    }
    char line[ 512 ];
    bool found = false;
    // 首行为表头；字段以小端 hex 存储：Destination/Gateway/...
    while ( std::fgets( line, sizeof( line ), f ) != nullptr )
    {
        char iface_name[ 64 ] = { 0 };
        unsigned int dest = 0, gw = 0;
        if ( std::sscanf( line,
                          "%63s %x %x",
                          iface_name,
                          &dest,
                          &gw )
             != 3 )
        {
            continue;
        }
        if ( dest == 0 && gw != 0 )
        {
            char buf[ INET_ADDRSTRLEN ] = { 0 };
            in_addr a {};
            a.s_addr = gw;
            if ( ::inet_ntop( AF_INET, &a, buf, sizeof( buf ) ) != nullptr )
            {
                iface   = iface_name;
                gateway = buf;
                found   = true;
            }
            break;
        }
    }
    std::fclose( f );
    return found;
}

#else
// ---- Windows：Winsock2 TCP 实现（事件循环改造配套；DESIGN §10 首版
// select/poll 策略）。UDP/IPC/网卡枚举仍后置，返回失败。----
// winsock2/ws2tcpip 已在上方文件头部按全局作用域包含。
// 注：yymw::pal 由文件上方的 namespace 打开，此处不能再重复打开，
// 否则 Windows 分支多出两个未闭合的命名空间。
namespace {

bool fillAddrW( const std::string& ip, std::uint16_t port, sockaddr_in& sa )
{
    std::memset( &sa, 0, sizeof( sa ) );
    sa.sin_family = AF_INET;
    sa.sin_port   = htons( port );
    if ( ip.empty() || ip == "*" || ip == "0.0.0.0" )
    {
        sa.sin_addr.s_addr = htonl( INADDR_ANY );
        return true;
    }
    return ::inet_pton( AF_INET, ip.c_str(), &sa.sin_addr ) == 1;
}

std::string ipToStringW( const in_addr& a )
{
    char b[ INET_ADDRSTRLEN ] = { 0 };
    ::inet_ntop( AF_INET, &a, b, sizeof( b ) );
    return b;
}

bool fdSetReadable( int fd, int timeout_ms )
{
    fd_set r;
    FD_ZERO( &r );
    FD_SET( static_cast<SOCKET>( fd ), &r );
    timeval tv { timeout_ms / 1000, ( timeout_ms % 1000 ) * 1000 };
    return ::select( 0, &r, nullptr, nullptr, &tv ) > 0;
}

bool fdSetWritable( int fd, int timeout_ms )
{
    fd_set w;
    FD_ZERO( &w );
    FD_SET( static_cast<SOCKET>( fd ), &w );
    timeval tv { timeout_ms / 1000, ( timeout_ms % 1000 ) * 1000 };
    return ::select( 0, nullptr, &w, nullptr, &tv ) > 0;
}

}  // namespace

bool ensureWinsock()
{
    static bool ok = [] {
        WSADATA d;
        return ::WSAStartup( MAKEWORD( 2, 2 ), &d ) == 0;
    }();
    return ok;
}

void closeFd( int& fd )
{
    if ( fd >= 0 )
    {
        ::closesocket( static_cast<SOCKET>( fd ) );
        fd = -1;
    }
}

void shutdownFd( int fd )
{
    if ( fd >= 0 )
    {
        ::shutdown( static_cast<SOCKET>( fd ), SD_BOTH );
    }
}

int lastNetError()
{
    return ::WSAGetLastError();
}

bool socketError( int fd, int* err )
{
    if ( err == nullptr )
    {
        return false;
    }
    *err = 0;
    int sl = sizeof( *err );
    if ( ::getsockopt( static_cast<SOCKET>( fd ),
                       SOL_SOCKET,
                       SO_ERROR,
                       (char*)err,
                       &sl )
         != 0 )
    {
        *err = ::WSAGetLastError();
        return false;
    }
    return true;
}

bool setNonblock( int fd, bool on )
{
    u_long m = on ? 1 : 0;
    return ::ioctlsocket( static_cast<SOCKET>( fd ), FIONBIO, &m ) == 0;
}

bool setTcpNodelay( int fd )
{
    int on = 1;
    return ::setsockopt( static_cast<SOCKET>( fd ),
                         IPPROTO_TCP,
                         TCP_NODELAY,
                         (const char*)&on,
                         sizeof( on ) )
           == 0;
}

bool setRecvBuffer( int fd, std::uint32_t bytes )
{
    int v = static_cast<int>( bytes );
    return ::setsockopt( static_cast<SOCKET>( fd ),
                         SOL_SOCKET,
                         SO_RCVBUF,
                         (const char*)&v,
                         sizeof( v ) )
           == 0;
}

bool setSendBuffer( int fd, std::uint32_t bytes )
{
    int v = static_cast<int>( bytes );
    return ::setsockopt( static_cast<SOCKET>( fd ),
                         SOL_SOCKET,
                         SO_SNDBUF,
                         (const char*)&v,
                         sizeof( v ) )
           == 0;
}

int tcpListen( const std::string& bind_ip,
                std::uint16_t port,
                std::uint16_t* actual_port )
{
    if ( !ensureWinsock() )
    {
        return -1;
    }
    SOCKET s = ::socket( AF_INET, SOCK_STREAM, 0 );
    if ( s == INVALID_SOCKET )
    {
        return -1;
    }
    int on = 1;
    ::setsockopt( s, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof( on ) );
    sockaddr_in sa;
    if ( !fillAddrW( bind_ip, port, sa )
         || ::bind( s, (sockaddr*)&sa, sizeof( sa ) ) != 0
         || ::listen( s, 128 ) != 0 )
    {
        ::closesocket( s );
        return -1;
    }
    if ( actual_port )
    {
        sockaddr_in g;
        int sl = sizeof( g );
        if ( ::getsockname( s, (sockaddr*)&g, &sl ) == 0 )
        {
            *actual_port = ntohs( g.sin_port );
        }
    }
    return static_cast<int>( s );
}

int tcpAcceptOnce( int lfd, std::string& peer_ip, std::uint16_t& peer_port )
{
    sockaddr_in sa;
    int sl = sizeof( sa );
    SOCKET cfd = ::accept( static_cast<SOCKET>( lfd ), (sockaddr*)&sa, &sl );
    if ( cfd == INVALID_SOCKET )
    {
        return -1;
    }
    peer_ip   = ipToStringW( sa.sin_addr );
    peer_port = ntohs( sa.sin_port );
    setTcpNodelay( static_cast<int>( cfd ) );
    return static_cast<int>( cfd );
}

int tcpAccept( int lfd,
                std::string& peer_ip,
                std::uint16_t& peer_port,
                int timeout_ms )
{
    if ( !fdSetReadable( lfd, timeout_ms ) )
    {
        return -1;
    }
    return tcpAcceptOnce( lfd, peer_ip, peer_port );
}

int tcpStartConnect( const std::string& ip, std::uint16_t port )
{
    if ( !ensureWinsock() )
    {
        return -1;
    }
    SOCKET s = ::socket( AF_INET, SOCK_STREAM, 0 );
    if ( s == INVALID_SOCKET )
    {
        return -1;
    }
    sockaddr_in sa;
    if ( !fillAddrW( ip, port, sa ) )
    {
        ::closesocket( s );
        return -1;
    }
    u_long on = 1;
    ::ioctlsocket( s, FIONBIO, &on );
    if ( ::connect( s, (sockaddr*)&sa, sizeof( sa ) ) == 0 )
    {
        return static_cast<int>( s );
    }
    if ( ::WSAGetLastError() == WSAEWOULDBLOCK )
    {
        return static_cast<int>( s );  // 连接进行中
    }
    ::closesocket( s );
    return -1;
}

int tcpConnect( const std::string& ip, std::uint16_t port, int timeout_ms )
{
    int fd = tcpStartConnect( ip, port );
    if ( fd < 0 )
    {
        return -1;
    }
    if ( !fdSetWritable( fd, timeout_ms ) )
    {
        closeFd( fd );
        return -1;
    }
    int err      = 0;
    int el       = sizeof( err );
    ::getsockopt( static_cast<SOCKET>( fd ),
                  SOL_SOCKET,
                  SO_ERROR,
                  (char*)&err,
                  &el );
    if ( err != 0 )
    {
        closeFd( fd );
        return -1;
    }
    setTcpNodelay( fd );
    return fd;
}

bool sendAll( int fd, const void* buf, std::size_t len )
{
    const char* p   = static_cast<const char*>( buf );
    std::size_t off = 0;
    while ( off < len )
    {
        int n = ::send( static_cast<SOCKET>( fd ), p + off,
                        static_cast<int>( len - off ), 0 );
        if ( n <= 0 )
        {
            return false;
        }
        off += static_cast<std::size_t>( n );
    }
    return true;
}

bool sendAll( int fd, const void* buf, std::size_t len, int* err )
{
    const char* p   = static_cast<const char*>( buf );
    std::size_t off = 0;
    while ( off < len )
    {
        int n = ::send( static_cast<SOCKET>( fd ), p + off,
                        static_cast<int>( len - off ), 0 );
        if ( n <= 0 )
        {
            if ( err )
            {
                *err = ::WSAGetLastError();
            }
            return false;
        }
        off += static_cast<std::size_t>( n );
    }
    return true;
}

int recvSome( int fd, std::string& acc, int timeout_ms )
{
    if ( !fdSetReadable( fd, timeout_ms ) )
    {
        return 0;
    }
    return recvSomeNonblock( fd, acc );
}

int recvSomeNonblock( int fd, std::string& acc )
{
    char tmp[ 65536 ];
    int n = ::recv( static_cast<SOCKET>( fd ), tmp, sizeof( tmp ), 0 );
    if ( n > 0 )
    {
        acc.append( tmp, static_cast<std::size_t>( n ) );
        return 1;
    }
    if ( n == 0 )
    {
        return -1;  // 对端关闭
    }
    int e = ::WSAGetLastError();
    if ( e == WSAEWOULDBLOCK || e == WSAEINTR )
    {
        return 0;
    }
    return -1;
}

bool sendOnce( int fd,
                const void* buf,
                std::size_t len,
                std::size_t* sent,
                int* err )
{
    int n = ::send( static_cast<SOCKET>( fd ),
                    static_cast<const char*>( buf ),
                    static_cast<int>( len ),
                    0 );
    if ( n >= 0 )
    {
        if ( sent )
        {
            *sent = static_cast<std::size_t>( n );
        }
        if ( err )
        {
            *err = 0;
        }
        return true;
    }
    if ( sent )
    {
        *sent = 0;
    }
    if ( err )
    {
        *err = ::WSAGetLastError();
    }
    return false;
}

// 内核级 TCP keepalive：SIO_KEEPALIVE_VALS（探测次数 Windows 固定 10 次
// 不可调）。失败静默返回 false——应用层心跳兜底。
bool setTcpKeepalive( int fd, int idle_s, int intvl_s, int cnt_s )
{
    (void)cnt_s;
    DWORD ka[ 3 ] = { 1,
                      static_cast<DWORD>( idle_s ) * 1000u,
                      static_cast<DWORD>( intvl_s ) * 1000u };
    DWORD ret = 0;
    return ::WSAIoctl( static_cast<SOCKET>( fd ),
                       SIO_KEEPALIVE_VALS,
                       ka,
                       sizeof( ka ),
                       nullptr,
                       0,
                       &ret,
                       nullptr,
                       nullptr )
           == 0;
}

int udpOpen( const std::string&, std::uint16_t, bool, std::uint16_t* )
{
    return -1;
}

bool udpSendto( int,
                 const std::string&,
                 std::uint16_t,
                 const void*,
                 std::size_t )
{
    return false;
}

int udpRecvfrom( int, void*, std::size_t, std::string&, std::uint16_t&, int )
{
    return -1;
}

int udpJoinMulticast( std::uint16_t,
                        const std::string&,
                        const std::string&,
                        std::uint16_t* )
{
    return -1;
}

bool udpSetMulticastOut( int, const std::string&, bool )
{
    return false;
}

bool udpEnableBroadcast( int )
{
    return false;
}

int ipcBind( const std::string& )
{
    return -1;
}

int ipcBindAuto( std::string& )
{
    return -1;
}

bool ipcSendto( int, const std::string&, const void*, std::size_t )
{
    return false;
}

int ipcRecvfrom( int, void*, std::size_t, std::string&, int )
{
    return -1;
}

bool listIfaceStates( std::vector<IfaceState>& )
{
    return false;
}

bool defaultRoute( std::string&, std::string& )
{
    return false;
}
#endif

}  // namespace pal
}  // namespace yymw
