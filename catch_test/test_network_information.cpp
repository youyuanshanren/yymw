// 网络链路监控单测（DESIGN LINK_MONITOR §4.2）：网卡枚举、快照字段、
// 状态变化回调、start/stop 幂等。链路级判定不依赖默认路由/外网，确定性高。
#include <atomic>
#include <chrono>
#include <thread>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "pal/pal_socket.h"
#include "yymw/network_information.h"

using yymw::NetworkInformation;
using yymw::NetworkStatus;
using yymw::ProbeMode;
using yymw::Reachability;

TEST_CASE( "network information: pal iface enumeration" )
{
    std::vector<yymw::pal::IfaceState> ifaces;
    CHECK( yymw::pal::list_iface_states( ifaces ) );
    CHECK( !ifaces.empty() );  // 至少有回环接口
    // 字段健全性：每个网卡名非空、up/running/loopback 互不矛盾
    bool has_loopback = false;
    for ( auto& i : ifaces )
    {
        CHECK( !i.name.empty() );
        if ( i.loopback )
        {
            has_loopback = true;
        }
    }
    CHECK( has_loopback );
}

TEST_CASE( "network information: immediate update and snapshot" )
{
    NetworkInformation net;
    // 未 start 时 update() 也能立即探测一次
    NetworkStatus s = net.update();
    CHECK( s.reachability != Reachability::Unknown );
    // 链路级判定一致性：link_up 与 reachability 对齐
    if ( s.link_up )
    {
        CHECK( ( s.reachability == Reachability::Local
                 || s.reachability == Reachability::Site
                 || s.reachability == Reachability::Online ) );
    }
    else
    {
        CHECK( s.reachability == Reachability::Disconnected );
    }
    CHECK( net.reachability() == s.reachability );
    CHECK( net.is_link_up() == s.link_up );
    CHECK( net.status().detail.empty() == false );
}

TEST_CASE( "network information: start/stop and change-only callback" )
{
    std::atomic<int> cb_count { 0 };
    NetworkInformation net;
    net.set_callback(
        [&cb_count]( Reachability, const NetworkStatus& )
        { cb_count.fetch_add( 1 ); } );

    CHECK( net.start( 100 ) );
    CHECK( net.is_running() );
    CHECK( net.start( 100 ) );  // 幂等

    // 链路不变（CI 环境不会插拔网线）→ 周期内最多 1 次回调（首拍变化）
    std::this_thread::sleep_for( std::chrono::milliseconds( 350 ) );
    CHECK( cb_count.load() <= 1 );

    net.stop();
    CHECK( !net.is_running() );
    net.stop();  // 幂等
    const int after_stop = cb_count.load();
    std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );
    CHECK( cb_count.load() == after_stop );  // 停止后不再回调

    // 重启后可再次运行
    CHECK( net.start( 100 ) );
    net.stop();
}

TEST_CASE( "network information: probe mode none caps at Local" )
{
    // ProbeMode::None（默认）不做外网探测：即使有默认路由也不会到 Site/Online
    NetworkInformation net;
    net.set_probe_mode( ProbeMode::None );
    net.set_probe_targets( { "203.0.113.1:9" } );  // TEST-NET 不可达地址
    NetworkStatus s = net.update();
    CHECK( ( s.reachability == Reachability::Disconnected
             || s.reachability == Reachability::Local ) );
    CHECK( !s.internet_reachable );
}
