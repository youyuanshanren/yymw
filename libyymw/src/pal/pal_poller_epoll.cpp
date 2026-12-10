/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Poller epoll 后端（Linux/Android）：epoll + eventfd 唤醒
 * @file    pal_poller_epoll.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-10
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "pal_poller.h"

#if !defined( _WIN32 ) && ( defined( __linux__ ) || defined( __ANDROID__ ) )

#include <cerrno>
#include <cstddef>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <unordered_map>

namespace yymw {
namespace pal {
namespace {

// 注册项：epoll data.ptr 指向 Entry（State 的 map 独占持有，Mod/Del 时释放）；
// 唤醒通道用 data.ptr == nullptr + data.fd 标记区分。
struct Entry
{
    int fd;
    void* ud;
};

struct EpollState
{
    int ep      = -1;
    int wake_fd = -1;
    std::unordered_map<int, Entry*> entries;
};

std::uint32_t toEpoll( std::uint32_t ev )
{
    std::uint32_t e = EPOLLRDHUP;  // 对端半关/断开始终上报（映射 kPollHup）
    if ( ev & kPollIn )
    {
        e |= EPOLLIN;
    }
    if ( ev & kPollOut )
    {
        e |= EPOLLOUT;
    }
    return e;
}

void fromEpoll( std::uint32_t e, std::uint32_t& out )
{
    std::uint32_t v = 0;
    if ( e & EPOLLIN )
    {
        v |= kPollIn;
    }
    if ( e & EPOLLOUT )
    {
        v |= kPollOut;
    }
    if ( e & EPOLLERR )
    {
        v |= kPollErr;
    }
    if ( ( e & EPOLLHUP ) != 0 || ( e & EPOLLRDHUP ) != 0 )
    {
        v |= kPollHup;
    }
    out = v;
}

}  // namespace

PollerHandle pollerCreate()
{
    auto* s = new EpollState();
    s->ep   = ::epoll_create1( EPOLL_CLOEXEC );
    if ( s->ep < 0 )
    {
        delete s;
        return nullptr;
    }
    s->wake_fd =
        ::eventfd( 0, EFD_CLOEXEC | EFD_NONBLOCK );
    if ( s->wake_fd < 0 )
    {
        ::close( s->ep );
        delete s;
        return nullptr;
    }
    epoll_event ev {};
    ev.events = EPOLLIN;
    ev.data.ptr = nullptr;
    if ( ::epoll_ctl( s->ep, EPOLL_CTL_ADD, s->wake_fd, &ev ) != 0 )
    {
        ::close( s->wake_fd );
        ::close( s->ep );
        delete s;
        return nullptr;
    }
    return s;
}

void pollerDestroy( PollerHandle h )
{
    auto* s = static_cast<EpollState*>( h );
    if ( s == nullptr )
    {
        return;
    }
    for ( auto& kv : s->entries )
    {
        delete kv.second;
    }
    if ( s->wake_fd >= 0 )
    {
        ::close( s->wake_fd );
    }
    if ( s->ep >= 0 )
    {
        ::close( s->ep );
    }
    delete s;
}

bool pollerAdd( PollerHandle h, int fd, std::uint32_t ev, void* ud )
{
    auto* s = static_cast<EpollState*>( h );
    if ( s == nullptr || fd < 0 || s->entries.count( fd ) != 0 )
    {
        return false;
    }
    auto* en      = new Entry { fd, ud };
    epoll_event e {};
    e.events   = toEpoll( ev );
    e.data.ptr = en;
    if ( ::epoll_ctl( s->ep, EPOLL_CTL_ADD, fd, &e ) != 0 )
    {
        delete en;
        return false;
    }
    s->entries.emplace( fd, en );
    return true;
}

bool pollerMod( PollerHandle h, int fd, std::uint32_t ev, void* ud )
{
    auto* s = static_cast<EpollState*>( h );
    if ( s == nullptr || fd < 0 )
    {
        return false;
    }
    auto it = s->entries.find( fd );
    if ( it == s->entries.end() )
    {
        return false;
    }
    it->second->ud = ud;
    epoll_event e {};
    e.events      = toEpoll( ev );
    e.data.ptr    = it->second;
    return ::epoll_ctl( s->ep, EPOLL_CTL_MOD, fd, &e ) == 0;
}

bool pollerDel( PollerHandle h, int fd )
{
    auto* s = static_cast<EpollState*>( h );
    if ( s == nullptr || fd < 0 )
    {
        return false;
    }
    auto it = s->entries.find( fd );
    if ( it == s->entries.end() )
    {
        return false;
    }
    epoll_event e {};
    bool ok = ::epoll_ctl( s->ep, EPOLL_CTL_DEL, fd, &e ) == 0;
    delete it->second;
    s->entries.erase( it );
    return ok;
}

int pollerWait( PollerHandle h, PollerEvent* out, int max, int timeout_ms )
{
    auto* s = static_cast<EpollState*>( h );
    if ( s == nullptr || out == nullptr || max <= 0 )
    {
        return -1;
    }
    epoll_event evs[ 128 ];
    int cap = max < 128 ? max : 128;
    int n   = ::epoll_wait( s->ep, evs, cap, timeout_ms );
    if ( n < 0 )
    {
        return ( errno == EINTR ) ? 0 : -1;
    }
    int emitted = 0;
    for ( int i = 0; i < n && emitted < max; ++i )
    {
        if ( evs[ i ].data.ptr == nullptr )
        {
            // 内建唤醒通道：读清 eventfd 计数后以 fd=-1 输出
            std::uint64_t one = 0;
            while ( ::read( s->wake_fd, &one, sizeof( one ) )
                        == static_cast<ssize_t>( sizeof( one ) ) )
            {
            }
            out[ emitted ].fd     = -1;
            out[ emitted ].events = kPollIn;
            out[ emitted ].ud     = nullptr;
            ++emitted;
            continue;
        }
        auto* en        = static_cast<Entry*>( evs[ i ].data.ptr );
        out[ emitted ].fd     = en->fd;
        out[ emitted ].ud     = en->ud;
        fromEpoll( evs[ i ].events, out[ emitted ].events );
        ++emitted;
    }
    return emitted;
}

bool pollerWake( PollerHandle h )
{
    auto* s = static_cast<EpollState*>( h );
    if ( s == nullptr || s->wake_fd < 0 )
    {
        return false;
    }
    std::uint64_t one = 1;
    ssize_t n         = ::write( s->wake_fd, &one, sizeof( one ) );
    return n == static_cast<ssize_t>( sizeof( one ) ) || errno == EAGAIN;
}

bool pollerEventIsWake( const PollerEvent& e )
{
    return e.fd == -1;
}

}  // namespace pal
}  // namespace yymw

#endif  // !defined(_WIN32) && (__linux__ || __ANDROID__)
