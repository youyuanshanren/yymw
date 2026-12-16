/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   AF_UNIX 数据报单包安全上限（留出分块头，避免超 netlink 数据报上限）
 * @file    ipc_transport.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "ipc_transport.h"

#include <unistd.h>
#include <vector>

#include "../../pal/pal_socket.h"
#include "../common.h"

namespace yymw {
namespace core {
namespace {
// AF_UNIX 数据报单包安全上限（留出分块头，避免超 netlink 数据报上限）
constexpr std::size_t kIpcDatagram = 8192;
}  // namespace

IpcTransport::IpcTransport( NodeContext& ctx )
    : ctx_( ctx )
    , splitter_( kIpcDatagram )
{
}

IpcTransport::~IpcTransport()
{
    shutdown();
}

void IpcTransport::setFrameSink( FrameSink s )
{
    sink_ = std::move( s );
}

bool IpcTransport::open( const std::string& path, std::string* bound_path )
{
    std::string actual;
    int fd = -1;
    if ( path.empty() )
    {
        fd = pal::ipcBindAuto( actual );
    }
    else
    {
        fd     = pal::ipcBind( path );
        actual = path;
    }
    if ( fd < 0 )
    {
        YYMW_CORE_LOG( 1, "ipc bind %s failed", path.c_str() );
        return false;
    }
    fd_ = fd;
    // 收发缓冲独立配置（net.ipc_rcvbuf_bytes / ipc_sndbuf_bytes，默认 4MB，0 =
    // 系统 默认）：大帧分块突发（≥8KB/块）时避免缓冲溢出导致 sendto 失败。
    const std::uint32_t rcv = ctx_.config ? ctx_.config->net.ipc_rcvbuf_bytes
                                          : ( 4u << 20 );
    const std::uint32_t snd = ctx_.config ? ctx_.config->net.ipc_sndbuf_bytes
                                          : ( 4u << 20 );
    if ( rcv > 0 )
    {
        pal::setRecvBuffer( fd_, rcv );
    }
    if ( snd > 0 )
    {
        pal::setSendBuffer( fd_, snd );
    }
    {
        std::lock_guard<std::mutex> lk( path_m_ );
        bound_path_ = actual;
    }
    if ( bound_path )
    {
        *bound_path = actual;
    }
    recv_thread_ = std::thread( &IpcTransport::recvLoop, this );
    return true;
}

void IpcTransport::addPeer( const std::string& node_id, const std::string& p )
{
    std::lock_guard<std::mutex> lk( m_ );
    peers_[ node_id ] = p;
}

void IpcTransport::removePeer( const std::string& node_id )
{
    std::lock_guard<std::mutex> lk( m_ );
    peers_.erase( node_id );
}

std::string IpcTransport::boundPath() const
{
    std::lock_guard<std::mutex> lk( path_m_ );
    return bound_path_;
}

bool IpcTransport::sendToNode( const std::string& node_id,
                                 const std::string& bytes )
{
    if ( fd_ < 0 )
    {
        return false;
    }
    std::string dst;
    {
        std::lock_guard<std::mutex> lk( m_ );
        auto it = peers_.find( node_id );
        if ( it == peers_.end() )
        {
            return false;
        }
        dst = it->second;
    }
    auto dgrams = splitter_.split( ctx_.uuid_hex, bytes );
    if ( dgrams.empty() )
    {
        return false;
    }
    bool all_ok = true;
    for ( auto& d : dgrams )
    {
        if ( !pal::ipcSendto( fd_, dst, d.data(), d.size() ) )
        {
            all_ok = false;
        }
    }
    if ( all_ok )
    {
        sent_frames_.fetch_add( 1, std::memory_order_relaxed );
    }
    return all_ok;
}

void IpcTransport::recvLoop()
{
    std::vector<char> buf( kIpcDatagram + 64 );
    std::string out;
    while ( !stop_.load() )
    {
        std::string from;
        int n = pal::ipcRecvfrom( fd_, buf.data(), buf.size(), from, 100 );
        if ( n <= 0 )
        {
            continue;
        }
        int rc =
            reassembler_.feed( buf.data(), static_cast<std::size_t>( n ), out );
        reassembler_.purgeExpired();
        if ( rc != 1 )
        {
            continue;
        }
        Frame f;
        std::size_t consumed  = 0;
        std::size_t max_frame = ctx_.config ? ctx_.config->net.max_frame_bytes
                                            : ( 64u << 20 );
        auto st =
            decodeFrame( out.data(), out.size(), max_frame, f, consumed );
        if ( st != DecodeStatus::Ok )
        {
            continue;
        }
        recv_frames_.fetch_add( 1, std::memory_order_relaxed );
        if ( sink_ )
        {
            sink_( reassembler_.lastSrc(), f );
        }
    }
}

void IpcTransport::shutdown()
{
    stop_.store( true );
    std::string path;
    {
        std::lock_guard<std::mutex> lk( path_m_ );
        path.swap( bound_path_ );
    }
    if ( fd_ >= 0 )
    {
        pal::closeFd( fd_ );
    }
    if ( recv_thread_.joinable() )
    {
        recv_thread_.join();
    }
    if ( !path.empty() )
    {
#if !defined( _WIN32 )
        ::unlink( path.c_str() );  // 清理套接字文件（Windows 端点为
                                   // "127.0.0.1:port"，无文件可清理）
#endif
    }
    std::lock_guard<std::mutex> lk( m_ );
    peers_.clear();
}

}  // namespace core
}  // namespace yymw
