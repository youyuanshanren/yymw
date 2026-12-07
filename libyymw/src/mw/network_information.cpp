/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   网络链路监控实现：周期探测网卡链路/地址/默认路由/外网可达性
 * @file    network_information.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 *          探测链（DESIGN LINK_MONITOR_RECONNECT_DESIGN.md §4.2）：
 *            getifaddrs 聚合 IFF_UP/IFF_RUNNING -> 活动网卡 IPv4 地址
 *            -> 默认路由（/proc/net/route）-> 外网 TCP 探测（仅 Internet 模式）
 *          仅 Reachability 变化时回调；探测在内部工作线程执行。
 ************************************************************************/

#include "yymw/network_information.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>

#include "pal/pal_socket.h"
#include "pal/pal_time.h"

namespace yymw {
namespace {

NetworkStatus probe_once( ProbeMode mode,
                          const std::vector<std::string>& targets,
                          int probe_timeout_ms )
{
    NetworkStatus s;

    // 1) 网卡链路（getifaddrs 聚合；平台不支持 → 未知态）
    std::vector<pal::IfaceState> ifaces;
    if ( !pal::list_iface_states( ifaces ) )
    {
        s.reachability = Reachability::Unknown;
        s.detail       = "无法枚举网卡状态";
        return s;
    }
    std::string active_iface;
    std::string active_addr;
    bool link_up = false;
    bool has_addr = false;
    for ( auto& i : ifaces )
    {
        if ( i.loopback )
        {
            continue;
        }
        if ( i.up && i.running )
        {
            link_up = true;
            if ( !i.ipv4.empty() )
            {
                has_addr     = true;
                active_iface = i.name;
                active_addr  = i.ipv4;
            }
        }
    }
    s.link_up     = link_up;
    s.has_address = has_addr;
    s.iface       = active_iface;
    s.address     = active_addr;

    // 2) 判定：链路未插/无地址 → Disconnected；有地址 → Local（链路级）
    if ( !link_up )
    {
        s.reachability = Reachability::Disconnected;
        s.detail       = "链路未插或未 running";
        return s;
    }
    if ( !has_addr )
    {
        s.reachability = Reachability::Disconnected;
        s.detail       = "链路已 up 但没有可用地址";
        return s;
    }
    s.reachability = Reachability::Local;
    s.detail       = "链路可用";

    // 3) 外网探测（仅 Internet 模式）：有默认路由才探测
    if ( mode != ProbeMode::Internet )
    {
        return s;
    }
    std::string gw_iface, gw;
    s.has_default_route = pal::default_route( gw_iface, gw );
    s.gateway           = gw;
    if ( !s.has_default_route )
    {
        s.detail = "有地址但无默认路由";
        return s;  // Local
    }
    s.internet_reachable = false;
    for ( auto& t : targets )
    {
        // "host:port"
        auto c   = t.rfind( ':' );
        if ( c == std::string::npos || c + 1 >= t.size() )
        {
            continue;
        }
        std::string host = t.substr( 0, c );
        int port         = std::atoi( t.c_str() + c + 1 );
        if ( host.empty() || port <= 0 )
        {
            continue;
        }
        int fd = pal::tcp_connect( host,
                                   static_cast<std::uint16_t>( port ),
                                   probe_timeout_ms );
        if ( fd >= 0 )
        {
            pal::close_fd( fd );
            s.internet_reachable = true;
            s.reachability       = Reachability::Online;
            s.detail             = "外网可达";
            return s;
        }
    }
    s.reachability = Reachability::Site;
    s.detail       = "有默认路由但外网探测失败";
    return s;
}

bool same_state( const NetworkStatus& a, const NetworkStatus& b )
{
    return a.reachability == b.reachability && a.link_up == b.link_up
           && a.has_address == b.has_address
           && a.has_default_route == b.has_default_route
           && a.internet_reachable == b.internet_reachable
           && a.iface == b.iface && a.address == b.address
           && a.gateway == b.gateway;
}

}  // namespace

NetworkInformation::NetworkInformation() = default;

NetworkInformation::~NetworkInformation()
{
    stop();
}

bool NetworkInformation::start( int interval_ms )
{
    if ( run_.load() )
    {
        return true;
    }
    interval_ms_.store( std::max( 100, interval_ms ) );
    run_.store( true );
    worker_ = std::thread( &NetworkInformation::loop, this );
    return true;
}

void NetworkInformation::stop()
{
    if ( !run_.exchange( false ) )
    {
        return;
    }
    poke_.store( true );
    if ( worker_.joinable() )
    {
        worker_.join();
    }
}

bool NetworkInformation::is_running() const
{
    return run_.load();
}

void NetworkInformation::loop()
{
    while ( run_.load() )
    {
        NetworkStatus s = probe_once( probe_mode_, probe_targets_, probe_timeout_ms_ );
        NetworkStatus prev;
        Callback cb;
        {
            std::lock_guard<std::mutex> lk( st_m_ );
            prev = last_;
            last_ = s;
        }
        {
            std::lock_guard<std::mutex> lk( cb_m_ );
            cb = cb_;
        }
        if ( cb && prev.reachability != s.reachability )
        {
            cb( s.reachability, s );
        }
        // 分片睡眠：响应 stop / update() 的立即探测
        const int total = interval_ms_.load();
        for ( int waited = 0;
              waited < total && run_.load() && !poke_.exchange( false );
              waited += 20 )
        {
            pal::sleep_ms( 20 );
        }
    }
}

NetworkStatus NetworkInformation::update()
{
    NetworkStatus s = probe_once( probe_mode_, probe_targets_, probe_timeout_ms_ );
    Callback cb;
    {
        NetworkStatus prev;
        {
            std::lock_guard<std::mutex> lk( st_m_ );
            prev   = last_;
            last_  = s;
        }
        if ( prev.reachability != s.reachability )
        {
            std::lock_guard<std::mutex> lk( cb_m_ );
            cb = cb_;
        }
    }
    if ( cb )
    {
        cb( s.reachability, s );
    }
    poke_.store( true );  // 唤醒周期循环立即探测一拍
    return s;
}

Reachability NetworkInformation::reachability() const
{
    std::lock_guard<std::mutex> lk( st_m_ );
    return last_.reachability;
}

NetworkStatus NetworkInformation::status() const
{
    std::lock_guard<std::mutex> lk( st_m_ );
    return last_;
}

bool NetworkInformation::is_link_up() const
{
    std::lock_guard<std::mutex> lk( st_m_ );
    return last_.link_up;
}

void NetworkInformation::set_callback( Callback cb )
{
    std::lock_guard<std::mutex> lk( cb_m_ );
    cb_ = std::move( cb );
}

void NetworkInformation::set_probe_mode( ProbeMode mode )
{
    probe_mode_ = mode;
}

void NetworkInformation::set_probe_targets( std::vector<std::string> targets )
{
    probe_targets_ = std::move( targets );
}

void NetworkInformation::set_probe_timeout_ms( int timeout_ms )
{
    probe_timeout_ms_ = std::max( 50, timeout_ms );
}

void NetworkInformation::set_interval_ms( int interval_ms )
{
    interval_ms_.store( std::max( 100, interval_ms ) );
    poke_.store( true );
}

}  // namespace yymw
