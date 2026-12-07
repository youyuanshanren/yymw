/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   已停过，仅确保 join
 * @file    datagram_transport.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "datagram_transport.h"

#include <vector>

#include "../../pal/pal_socket.h"
#include "../common.h"

namespace yymw {
namespace core {
namespace {
constexpr std::size_t kMaxDatagram = 1472;  // 65507 上限下常见安全 MTU 分片单元
}  // namespace

DatagramTransport::DatagramTransport( NodeContext& ctx, Mode mode )
    : ctx_( ctx )
    , mode_( mode )
    , splitter_( kMaxDatagram )
{
    reassembler_ = DatagramReassembler {};
}

DatagramTransport::~DatagramTransport()
{
    shutdown();
}

void DatagramTransport::setFrameSink( FrameSink s )
{
    sink_ = std::move( s );
}

TransportKind DatagramTransport::kind() const
{
    switch ( mode_ )
    {
        case Mode::Udp :
            return TransportKind::Udp;
        case Mode::Multicast :
            return TransportKind::Multicast;
        case Mode::Broadcast :
            return TransportKind::Broadcast;
    }
    return TransportKind::Unknown;
}

bool DatagramTransport::openBind( const std::string& bind_ip,
                                   std::uint16_t port,
                                   std::uint16_t* actual )
{
    std::uint16_t got = 0;
    int fd            = pal::udpOpen( bind_ip, port, true, &got );
    if ( fd < 0 )
    {
        YYMW_CORE_LOG( 1, "udp open bind %s:%u failed", bind_ip.c_str(), port );
        return false;
    }
    if ( mode_ == Mode::Broadcast )
    {
        pal::udpEnableBroadcast( fd );
    }
    if ( ctx_.config )
    {
        pal::setRecvBuffer( fd, ctx_.config->net.rcvbuf_bytes );
    }
    fd_         = fd;
    bound_port_ = got;
    if ( actual )
    {
        *actual = got;
    }
    recv_thread_ = std::thread( &DatagramTransport::recvLoop, this );
    return true;
}

bool DatagramTransport::openMulticast( std::uint16_t port,
                                        const std::string& group,
                                        const std::string& itf,
                                        std::uint16_t* actual )
{
    std::uint16_t got = 0;
    int fd            = pal::udpJoinMulticast( port, group, itf, &got );
    if ( fd < 0 )
    {
        YYMW_CORE_LOG(
            1, "udp join multicast %s:%u failed", group.c_str(), port );
        return false;
    }
    if ( !itf.empty() )
    {
        pal::udpSetMulticastOut(
            fd, itf, true );  // 允许本机组播回环，同机测试可见
    }
    fd_         = fd;
    bound_port_ = got;
    if ( actual )
    {
        *actual = got;
    }
    {
        std::lock_guard<std::mutex> lk( m_ );
        send_target_ = Addr { group, port };
    }
    recv_thread_ = std::thread( &DatagramTransport::recvLoop, this );
    return true;
}

void DatagramTransport::setSendTarget( const std::string& ip,
                                         std::uint16_t port )
{
    std::lock_guard<std::mutex> lk( m_ );
    send_target_ = Addr { ip, port };
}

void DatagramTransport::addPeer( const std::string& node_id,
                                  const std::string& ip,
                                  std::uint16_t port )
{
    std::lock_guard<std::mutex> lk( m_ );
    peers_[ node_id ] = Addr { ip, port };
}

void DatagramTransport::removePeer( const std::string& node_id )
{
    std::lock_guard<std::mutex> lk( m_ );
    peers_.erase( node_id );
}

bool DatagramTransport::sendToNode( const std::string& node_id,
                                      const std::string& bytes )
{
    if ( fd_ < 0 )
    {
        return false;
    }
    Addr dst;
    {
        std::lock_guard<std::mutex> lk( m_ );
        if ( mode_ == Mode::Udp )
        {
            auto it = peers_.find( node_id );
            if ( it == peers_.end() )
            {
                return false;
            }
            dst = it->second;
        }
        else
        {
            dst = send_target_;
            if ( dst.ip.empty() )
            {
                return false;
            }
        }
    }

    auto dgrams = splitter_.split( ctx_.uuid_hex, bytes );
    if ( dgrams.empty() )
    {
        return false;
    }
    bool all_ok = true;
    for ( auto& d : dgrams )
    {
        if ( !pal::udpSendto( fd_, dst.ip, dst.port, d.data(), d.size() ) )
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

void DatagramTransport::recvLoop()
{
    std::vector<char> buf( kMaxDatagram + 64 );
    std::string out;
    while ( !stop_.load() )
    {
        std::string ip;
        std::uint16_t port = 0;
        int n = pal::udpRecvfrom( fd_, buf.data(), buf.size(), ip, port, 100 );
        if ( n <= 0 )
        {
            continue;
        }
        int rc =
            reassembler_.feed( buf.data(), static_cast<std::size_t>( n ), out );
        reassembler_.purgeExpired();
        if ( rc != 1 )
        {
            continue;  // 需更多数据 / 非法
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

void DatagramTransport::shutdown()
{
    if ( stop_.exchange( true ) )
    {
        // 已停过，仅确保 join
    }
    if ( fd_ >= 0 )
    {
        pal::closeFd( fd_ );
    }
    if ( recv_thread_.joinable() )
    {
        recv_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lk( m_ );
        peers_.clear();
    }
}

}  // namespace core
}  // namespace yymw
