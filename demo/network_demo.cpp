// 网络链路监控 + 对端事件 demo（LINK_MONITOR_RECONNECT_DESIGN §4.2/§4.4）：
//   - NetworkInformation 周期打印链路状态变化（可拔插网线观察 Disconnected/Local 切换）；
//   - set_peer_event_callback 打印对端上/下线（拔线 → link_down/3009，
//     对端静默 → keepalive_timeout/3010，进程退出 → bye/disconnect）；
//   - Publisher::last_error() 查询最近发布失败的网络原因。
// 运行约 15 秒后自动退出。
#include <chrono>
#include <iostream>
#include <thread>

#include "yymw/error_code.h"
#include "yymw/middleware.h"
#include "yymw/network_information.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

int main()
{
    // 1) 链路监控（独立实例，应用也可自建网络面板）
    yymw::NetworkInformation net;
    net.set_callback(
        []( yymw::Reachability r, const yymw::NetworkStatus& s )
        {
            std::cout << "[link] " << yymw::reachability_name( r )
                      << " iface=" << s.iface << " addr=" << s.address
                      << " link_up=" << s.link_up
                      << ( s.detail.empty() ? "" : " detail=" + s.detail )
                      << std::endl;
        } );
    const yymw::NetworkStatus first = net.update();
    std::cout << "[link] initial: "
              << yymw::reachability_name( first.reachability ) << std::endl;
    net.start( 1000 );

    // 2) 中间件 + 对端事件
    yymw::Config cfg = yymw::Config::create_default();
    cfg.node_name = "network-demo";
    auto mw       = std::make_unique<yymw::Middleware>();
    if ( !mw->initialize( cfg ) )
    {
        std::cerr << "initialize failed" << std::endl;
        return 1;
    }
    mw->set_peer_event_callback(
        []( yymw::PeerEventKind k, const yymw::PeerEventInfo& i )
        {
            if ( k == yymw::PeerEventKind::Up )
            {
                std::cout << "[peer] UP   " << i.name << " (" << i.node_id
                          << ")" << std::endl;
            }
            else
            {
                std::cout << "[peer] DOWN " << i.node_id << " reason="
                          << i.reason << " code="
                          << static_cast<std::uint32_t>( i.error ) << " ("
                          << yymw::error_name( i.error ) << ")" << std::endl;
            }
        } );

    auto pub = mw->create_publisher( "demo/link" );
    auto sub = mw->create_subscriber( "demo/link",
                                      []( const yymw::Message& ) {} );

    // 3) 周期发布并演示 last_error 查询
    for ( int i = 0; i < 15; ++i )
    {
        if ( !pub->publish( "tick-" + std::to_string( i ) ) )
        {
            std::cout << "[pub ] failed: "
                      << yymw::error_name( pub->last_error() ) << std::endl;
        }
        std::this_thread::sleep_for( std::chrono::seconds( 1 ) );
    }

    std::cout << "[link] final  : "
              << yymw::reachability_name( net.reachability() ) << std::endl;
    sub->shutdown();
    pub->shutdown();
    net.stop();
    mw->shutdown();
    return 0;
}
