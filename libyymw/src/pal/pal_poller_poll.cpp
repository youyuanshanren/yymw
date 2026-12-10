/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Poller poll 后端（QNX 用 poll，Windows 用 WSAPoll）：poll +
 *          自环 UDP 唤醒通道。poll 无用户数据承载，State 内维护
 *          fd→(events,ud) 注册映射。
 * @file    pal_poller_poll.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-10
 * **********************************************************************
 * @remarks
 * 每次等待重建 pollfd 数组（O(n)），符合 QNX/Windows 后端的规模定位；
 * Linux/Android 走 epoll 后端（pal_poller_epoll.cpp）。
 ************************************************************************/

#include "pal_poller.h"

// 与 epoll 后端（pal_poller_epoll.cpp，Linux/Android）互斥编译：本文件覆盖
// 其余平台（QNX 用 poll，Windows 用 WSAPoll）。
#if defined( _WIN32 ) \
    || ( !defined( __linux__ ) && !defined( __ANDROID__ ) )

#if defined( _WIN32 )
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstring>
#include <unordered_map>
#include <vector>

#include "pal_socket.h"

namespace yymw {
namespace pal {
namespace {

#ifdef _WIN32
using PollFdT      = WSAPOLLFD;
constexpr short kR = POLLRDNORM;
constexpr short kW = POLLWRNORM;
#else
using PollFdT      = pollfd;
constexpr short kR = POLLIN;
constexpr short kW = POLLOUT;
#endif

// 注册项：poll 无用户数据承载，由 State 映射回传
struct Reg
{
    std::uint32_t ev;
    void* ud;
};

struct PollState
{
    // fd → (事件位, ud)；唤醒 socket 的 fd 也登记于此
    std::unordered_map<int, Reg> regs;
    int wake_fd = -1;  // 自环 UDP socket（自发自收）
    sockaddr_in wake_addr {};
};

// 自环 UDP 唤醒通道：bind 127.0.0.1 临时端口，Wake 时 sendto 自身 1 字节，
// Wait 检出可读后 recvfrom 清空。
bool openWakeChannel( PollState* s )
{
    int fd = ::socket( AF_INET, SOCK_DGRAM, 0 );
    if ( fd < 0 )
    {
        return false;
    }
    std::memset( &s->wake_addr, 0, sizeof( s->wake_addr ) );
    s->wake_addr.sin_family = AF_INET;
    // QNX 下 htonl 是宏（net/netbyte.h 按端序展开为常量），
    // 宏名后加 :: 全局作用域限定会编译失败，故不加限定直接调用。
    s->wake_addr.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    s->wake_addr.sin_port = 0;
    if ( ::bind( fd, (sockaddr*)&s->wake_addr, sizeof( s->wake_addr ) ) != 0 )
    {
        pal::closeFd( fd );
        return false;
    }
    socklen_t sl = sizeof( s->wake_addr );
    if ( ::getsockname( fd, (sockaddr*)&s->wake_addr, &sl ) != 0 )
    {
        pal::closeFd( fd );
        return false;
    }
    if ( !pal::setNonblock( fd, true ) )
    {
        pal::closeFd( fd );
        return false;
    }
    s->wake_fd = fd;
    return true;
}

std::uint32_t fromPoll( short re )
{
    std::uint32_t v = 0;
    if ( ( re & kR ) != 0 )
    {
        v |= kPollIn;
    }
    if ( ( re & kW ) != 0 )
    {
        v |= kPollOut;
    }
    if ( ( re & POLLNVAL ) != 0 )
    {
        v |= kPollErr;  // fd 非法（已关闭未 Del）
    }
    if ( ( re & POLLERR ) != 0 )
    {
        v |= kPollErr;
    }
    if ( ( re & POLLHUP ) != 0 )
    {
        v |= kPollHup;
    }
    return v;
}

}  // namespace

PollerHandle pollerCreate()
{
#ifdef _WIN32
    if ( !pal::ensureWinsock() )
    {
        return nullptr;
    }
#endif
    auto* s = new PollState();
    if ( !openWakeChannel( s ) )
    {
        delete s;
        return nullptr;
    }
    s->regs.emplace( s->wake_fd, Reg { kPollIn, nullptr } );
    return s;
}

void pollerDestroy( PollerHandle h )
{
    auto* s = static_cast<PollState*>( h );
    if ( s == nullptr )
    {
        return;
    }
    if ( s->wake_fd >= 0 )
    {
        pal::closeFd( s->wake_fd );
    }
    delete s;
}

bool pollerAdd( PollerHandle h, int fd, std::uint32_t ev, void* ud )
{
    auto* s = static_cast<PollState*>( h );
    if ( s == nullptr || fd < 0 || s->regs.count( fd ) != 0 )
    {
        return false;
    }
    s->regs.emplace( fd, Reg { ev, ud } );
    return true;
}

bool pollerMod( PollerHandle h, int fd, std::uint32_t ev, void* ud )
{
    auto* s = static_cast<PollState*>( h );
    if ( s == nullptr || fd < 0 )
    {
        return false;
    }
    auto it = s->regs.find( fd );
    if ( it == s->regs.end() )
    {
        return false;
    }
    it->second.ev = ev;
    it->second.ud = ud;
    return true;
}

bool pollerDel( PollerHandle h, int fd )
{
    auto* s = static_cast<PollState*>( h );
    if ( s == nullptr || fd < 0 )
    {
        return false;
    }
    return s->regs.erase( fd ) != 0;
}

int pollerWait( PollerHandle h, PollerEvent* out, int max, int timeout_ms )
{
    auto* s = static_cast<PollState*>( h );
    if ( s == nullptr || out == nullptr || max <= 0 )
    {
        return -1;
    }
    // 重建 pollfd 数组（含唤醒通道）
    std::vector<PollFdT> fds;
    fds.reserve( s->regs.size() );
    std::vector<int> order;
    order.reserve( s->regs.size() );
    for ( auto& kv : s->regs )
    {
        PollFdT p {};
#ifdef _WIN32
        p.fd = static_cast<SOCKET>( kv.first );
#else
        p.fd = kv.first;
#endif
        p.events = static_cast<short>( ( kv.second.ev & kPollIn ? kR : 0 )
                                       | ( kv.second.ev & kPollOut ? kW : 0 ) );
        p.revents = 0;
        order.push_back( kv.first );
        fds.push_back( p );
    }
    int r =
#ifdef _WIN32
        ::WSAPoll( fds.data(), static_cast<ULONG>( fds.size() ), timeout_ms );
#else
        ::poll( fds.data(), static_cast<nfds_t>( fds.size() ), timeout_ms );
#endif
    if ( r < 0 )
    {
#ifndef _WIN32
        return ( errno == EINTR ) ? 0 : -1;
#else
        return -1;
#endif
    }
    int emitted = 0;
    for ( std::size_t i = 0; i < fds.size() && emitted < max; ++i )
    {
        if ( fds[ i ].revents == 0 )
        {
            continue;
        }
        int fd = order[ i ];
        if ( fd == s->wake_fd )
        {
            // 消费唤醒报文后以 fd=-1 输出
            char buf[ 64 ];
            while ( ::recvfrom( s->wake_fd,
                                buf,
                                sizeof( buf ),
                                0,
                                nullptr,
                                nullptr )
                    > 0 )
            {
            }
            out[ emitted ].fd     = -1;
            out[ emitted ].events = kPollIn;
            out[ emitted ].ud     = nullptr;
            ++emitted;
            continue;
        }
        auto it = s->regs.find( fd );
        if ( it == s->regs.end() )
        {
            continue;
        }
        out[ emitted ].fd     = fd;
        out[ emitted ].events = fromPoll( fds[ i ].revents );
        out[ emitted ].ud     = it->second.ud;
        ++emitted;
    }
    return emitted;
}

bool pollerWake( PollerHandle h )
{
    auto* s = static_cast<PollState*>( h );
    if ( s == nullptr || s->wake_fd < 0 )
    {
        return false;
    }
    const char c = 'w';
#ifdef _WIN32
    int n = ::sendto( s->wake_fd,
                      &c,
                      1,
                      0,
                      (sockaddr*)&s->wake_addr,
                      sizeof( s->wake_addr ) );
#else
    ssize_t n = ::sendto( s->wake_fd,
                          &c,
                          1,
                          0,
                          (sockaddr*)&s->wake_addr,
                          sizeof( s->wake_addr ) );
#endif
    return n == 1;
}

bool pollerEventIsWake( const PollerEvent& e )
{
    return e.fd == -1;
}

}  // namespace pal
}  // namespace yymw

#endif  // poll 后端（QNX / Windows）
