/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   抽象命名空间：首字节为 '\0'，无需文件清理
 * @file    fd_channel.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yyshm/fd_channel.h"

#if !defined( _WIN32 )

#if !defined( _GNU_SOURCE )
#define _GNU_SOURCE  // struct ucred / SO_PEERCRED
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <thread>
#include <tuple>
#include <unistd.h>

#include "../../pal/pal_socket.h"

namespace yyshm {
namespace {

using SegmentKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;

SegmentKey keyOf( const Descriptor& d )
{
    return { d.segment_lo, d.segment_hi, d.generation };
}

std::string autoAddress( const std::string& uuid )
{
#if defined( __linux__ ) || defined( __ANDROID__ )
    // 抽象命名空间：首字节为 '\0'，无需文件清理
    std::string addr( 1, '\0' );
    addr += "yymw-fd-";
    addr += uuid.empty() ? "default" : uuid;
    return addr;
#else
    return "/tmp/yymw-fd-" + ( uuid.empty() ? std::string( "default" ) : uuid )
           + ".sock";
#endif
}

socklen_t fillAddr( const std::string& address, sockaddr_un& addr )
{
    std::memset( &addr, 0, sizeof( addr ) );
    addr.sun_family = AF_UNIX;

    if ( !address.empty() && address[ 0 ] == '\0' )
    {
        addr.sun_path[ 0 ]  = '\0';
        const std::size_t n = address.size() - 1 < sizeof( addr.sun_path ) - 2
                                  ? address.size() - 1
                                  : sizeof( addr.sun_path ) - 2;
        std::memcpy( addr.sun_path + 1, address.data() + 1, n );
        return static_cast<socklen_t>( offsetof( sockaddr_un, sun_path ) + 1
                                       + n );
    }

    std::strncpy( addr.sun_path, address.c_str(), sizeof( addr.sun_path ) - 1 );
    return static_cast<socklen_t>( offsetof( sockaddr_un, sun_path )
                                   + address.size() + 1 );
}

bool sendFd( int sock, const void* data, std::size_t len, int fd )
{
    iovec iov {};
    iov.iov_base = const_cast<void*>( data );
    iov.iov_len  = len;

    char control[ CMSG_SPACE( sizeof( int ) ) ] = {};
    msghdr msg {};
    msg.msg_iov        = &iov;
    msg.msg_iovlen     = 1;
    msg.msg_control    = control;
    msg.msg_controllen = sizeof( control );

    cmsghdr* cm    = CMSG_FIRSTHDR( &msg );
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type  = SCM_RIGHTS;
    cm->cmsg_len   = CMSG_LEN( sizeof( int ) );
    std::memcpy( CMSG_DATA( cm ), &fd, sizeof( int ) );

    return ::sendmsg( sock, &msg, 0 ) == static_cast<ssize_t>( len );
}

int recvFd( int sock, void* data, std::size_t len )
{
    iovec iov {};
    iov.iov_base = data;
    iov.iov_len  = len;

    char control[ CMSG_SPACE( sizeof( int ) ) ] = {};
    msghdr msg {};
    msg.msg_iov        = &iov;
    msg.msg_iovlen     = 1;
    msg.msg_control    = control;
    msg.msg_controllen = sizeof( control );

    const ssize_t n = ::recvmsg( sock, &msg, 0 );
    if ( n <= 0 )
    {
        return -1;
    }
    for ( cmsghdr* cm = CMSG_FIRSTHDR( &msg ); cm != nullptr;
          cm          = CMSG_NXTHDR( &msg, cm ) )
    {
        if ( cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS )
        {
            int fd = -1;
            std::memcpy( &fd, CMSG_DATA( cm ), sizeof( int ) );
            return fd;
        }
    }
    return -1;
}

class FdChannelImpl final : public FdChannel
{
public:
    ~FdChannelImpl() override { stop(); }

    bool start( const FdChannelOptions& opts, std::string* err )
    {
        // 首次启动时清理上一次进程非正常退出残留的 socket 文件
        yymw::pal::cleanupOrphanSockFiles();

        opts_    = opts;
        address_ = opts.address.empty() ? autoAddress( opts.uuid )
                                        : opts.address;

        // 显式地址兜底：Linux/Android 上，非抽象（首字节非 NUL）且非绝对（非
        // / 开头）路径自动转换为抽象命名空间套接字，避免在 cwd 产生 socket
        // 文件残留
#if defined( __ANDROID__ ) || defined( __linux__ )
        if ( !address_.empty()
             && address_[ 0 ] != '\0'
             && address_[ 0 ] != '/' )
        {
            std::string abs( 1, '\0' );
            abs += "yymw-fd-";
            abs += address_;
            address_ = std::move( abs );
        }
#endif

        listen_fd_ = ::socket( AF_UNIX, SOCK_SEQPACKET, 0 );
        if ( listen_fd_ < 0 )
        {
            if ( err )
            {
                *err = "fd_channel: socket failed";
            }
            return false;
        }

        sockaddr_un addr {};
        const socklen_t len = fillAddr( address_, addr );

        if ( !address_.empty() && address_[ 0 ] != '\0' )
        {
            ::unlink( address_.c_str() );
        }

        if ( ::bind( listen_fd_, reinterpret_cast<sockaddr*>( &addr ), len )
             != 0 )
        {
            if ( err )
            {
                *err = std::string( "fd_channel: bind failed: " )
                       + std::strerror( errno );
            }
            ::close( listen_fd_ );
            listen_fd_ = -1;
            return false;
        }
        if ( ::listen( listen_fd_, opts.backlog ) != 0 )
        {
            if ( err )
            {
                *err = "fd_channel: listen failed";
            }
            ::close( listen_fd_ );
            listen_fd_ = -1;
            return false;
        }

        thread_ = std::thread( [ this ] { loop(); } );
        return true;
    }

    [[nodiscard]] const std::string& address() const override
    {
        return address_;
    }

    bool registerSegment( std::uint64_t lo,
                           std::uint64_t hi,
                           std::uint64_t generation,
                           int fd ) override
    {
        // 只记录裸 fd，不 dup；fd 的所有权归 Segment。
        // sendmsg(SCM_RIGHTS) 本身会把 fd 复制到接收进程。
        std::lock_guard<std::mutex> lk( mutex_ );
        segments_[ { lo, hi, generation } ] = fd;
        return true;
    }

    void unregisterSegment( std::uint64_t lo,
                             std::uint64_t hi,
                             std::uint64_t generation ) override
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        segments_.erase( { lo, hi, generation } );
    }

    void stop() override
    {
        if ( stopped_.exchange( true ) )
        {
            return;
        }
        if ( listen_fd_ >= 0 )
        {
            ::shutdown( listen_fd_, SHUT_RDWR );
            ::close( listen_fd_ );
            listen_fd_ = -1;
        }
        if ( thread_.joinable() )
        {
            thread_.join();
        }
        // 段 fd 由 Segment 关闭，这里只清空索引
        std::lock_guard<std::mutex> lk( mutex_ );
        segments_.clear();

        if ( !address_.empty() && address_[ 0 ] != '\0' )
        {
            ::unlink( address_.c_str() );
        }
    }

    [[nodiscard]] const std::string& lastError() const override
    {
        return last_error_;
    }

private:
    void loop()
    {
        while ( !stopped_.load( std::memory_order_acquire ) )
        {
            pollfd pfd {};
            pfd.fd     = listen_fd_;
            pfd.events = POLLIN;

            const int r = ::poll( &pfd, 1, 200 );
            if ( r <= 0 )
            {
                continue;
            }

            const int client = ::accept( listen_fd_, nullptr, nullptr );
            if ( client < 0 )
            {
                continue;
            }
            handle( client );
            ::close( client );
        }
    }

    void handle( int client )
    {
#if defined( SO_PEERCRED )
        if ( opts_.verify_peer )
        {
            ucred cred {};
            socklen_t clen = sizeof( cred );
            if ( ::getsockopt( client, SOL_SOCKET, SO_PEERCRED, &cred, &clen )
                     == 0
                 && cred.uid != ::getuid() )
            {
                FdResponse resp;
                resp.status = static_cast<std::uint32_t>( FdStatus::Denied );
                ::send( client, &resp, sizeof( resp ), 0 );
                return;
            }
        }
#endif

        FdRequest req {};
        const ssize_t n = ::recv( client, &req, sizeof( req ), 0 );
        if ( n != static_cast<ssize_t>( sizeof( req ) )
             || req.magic != FdRequest::kMagic
             || req.version != FdRequest::kVersion
             || req.op != FdRequest::kOpGetFd )
        {
            FdResponse resp;
            resp.status = static_cast<std::uint32_t>( FdStatus::BadRequest );
            ::send( client, &resp, sizeof( resp ), 0 );
            return;
        }

        int fd = -1;
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            auto it = segments_.find(
                { req.segment_lo, req.segment_hi, req.generation } );
            if ( it != segments_.end() )
            {
                // 发送前后段可能被回收，dup 一份保证 sendmsg 期间有效
                fd = ::dup( it->second );
            }
        }

        if ( fd < 0 )
        {
            FdResponse resp;
            resp.status = static_cast<std::uint32_t>( FdStatus::NotFound );
            ::send( client, &resp, sizeof( resp ), 0 );
            return;
        }

        FdResponse resp;
        resp.status   = static_cast<std::uint32_t>( FdStatus::Ok );
        resp.fd_count = 1;
        if ( !sendFd( client, &resp, sizeof( resp ), fd ) )
        {
            last_error_ = "fd_channel: sendmsg failed";
        }
        ::close( fd );
    }

    FdChannelOptions opts_;
    std::string address_;
    int listen_fd_ = -1;
    std::atomic<bool> stopped_ { false };
    std::thread thread_;

    std::mutex mutex_;
    std::map<SegmentKey, int> segments_;
    std::string last_error_;
};

}  // namespace

FdChannel::Ptr FdChannel::createServer( const FdChannelOptions& opts,
                                         std::string* actual_address,
                                         std::string* err )
{
    auto impl = std::make_unique<FdChannelImpl>();
    if ( !impl->start( opts, err ) )
    {
        return nullptr;
    }
    if ( actual_address )
    {
        *actual_address = impl->address();
    }
    return impl;
}

int FdChannel::requestFd( const std::string& address,
                           const Descriptor& desc,
                           std::uint32_t timeout_ms,
                           std::string* err )
{
    const int sock = ::socket( AF_UNIX, SOCK_SEQPACKET, 0 );
    if ( sock < 0 )
    {
        if ( err )
        {
            *err = "fd_channel: socket failed";
        }
        return -1;
    }

    sockaddr_un addr {};
    const socklen_t len = fillAddr( address, addr );

    // 对端 accept 队列短暂繁忙时重试，避免 burst 场景下瞬时失败
    bool connected = false;
    for ( int attempt = 0; attempt < 8; ++attempt )
    {
        if ( ::connect( sock, reinterpret_cast<sockaddr*>( &addr ), len ) == 0 )
        {
            connected = true;
            break;
        }
        if ( errno == EINTR )
        {
            continue;
        }
        std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
    }
    if ( !connected )
    {
        if ( err )
        {
            *err = "fd_channel: connect failed";
        }
        ::close( sock );
        return -1;
    }

    timeval tv {};
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = ( timeout_ms % 1000 ) * 1000;
    ::setsockopt( sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof( tv ) );

    FdRequest req;
    req.segment_lo = desc.segment_lo;
    req.segment_hi = desc.segment_hi;
    req.generation = desc.generation;

    if ( ::send( sock, &req, sizeof( req ), 0 ) != sizeof( req ) )
    {
        if ( err )
        {
            *err = "fd_channel: send request failed";
        }
        ::close( sock );
        return -1;
    }

    FdResponse resp {};
    const int fd = recvFd( sock, &resp, sizeof( resp ) );
    ::close( sock );

    if ( fd < 0 )
    {
        if ( err )
        {
            *err = "fd_channel: no fd returned";
        }
        return -1;
    }
    if ( resp.status != static_cast<std::uint32_t>( FdStatus::Ok ) )
    {
        if ( err )
        {
            *err = "fd_channel: request rejected";
        }
        ::close( fd );
        return -1;
    }
    return fd;
}

}  // namespace yyshm

#endif  // !_WIN32
