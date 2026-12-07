/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   网络链路监控：网卡链路/地址/默认路由/外网探测，状态变化回调
 * @file    network_information.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 *          参照 Qt6 QNetworkInformation / yynet::NetworkInformation 设计：
 *          不存在全局单例，调用者自行持有实例；周期探测在内部工作线程
 *          执行，回调也在该线程触发，回调内不要做耗时操作。
 *          与 yynet 版的差异：设备间直连场景外网探测易误报（有 IP 无网关
 *          时链路完全可用），故默认 ProbeMode::None 只做链路级判定，需要
 *          Online/Site 语义的应用显式开启 Internet 探测。
 *          中间件内部用法见 DESIGN LINK_MONITOR_RECONNECT_DESIGN.md §4.2。
 ************************************************************************/

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yymw/export.h"

namespace yymw {

/************************************************************************
 * @brief   网络可达性等级（与 Qt QNetworkInformation::Reachability 对齐）
 * **********************************************************************
 * @remarks
 *          Disconnected : 网口未插 / 链路未 running / 没有可用地址
 *          Local        : 有地址但无默认路由（仅链路本地可达）
 *          Site         : 有默认路由但外网探测失败（仅 Internet 探测模式下）
 *          Online       : 外网探测成功（仅 Internet 探测模式下）
 ************************************************************************/
enum class YYMW_API Reachability : std::uint8_t
{
    Unknown = 0,
    Disconnected,
    Local,
    Site,
    Online,
};

/************************************************************************
 * @brief   可达性枚举转可读名称
 * @param   r
 * @return  返回 const char* 类型的值
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* reachability_name( Reachability r ) noexcept
{
    switch ( r )
    {
        case Reachability::Unknown :
            return "unknown";
        case Reachability::Disconnected :
            return "disconnected";
        case Reachability::Local :
            return "local";
        case Reachability::Site :
            return "site";
        case Reachability::Online :
            return "online";
    }
    return "unknown";
}

/************************************************************************
 * @brief   外网探测模式
 * **********************************************************************
 * @remarks
 *          None     : 只做链路级判定（默认；最高到 Local）
 *          Internet : 追加外网 TCP 探测（Site/Online 语义生效）
 ************************************************************************/
enum class YYMW_API ProbeMode : std::uint8_t
{
    None = 0,
    Internet,
};

/************************************************************************
 * @brief   一次探测得到的完整网络状态快照
 * **********************************************************************
 * @remarks
 *          快照按值传递，回调中持有的是触发那一刻的副本。
 ************************************************************************/
struct YYMW_API NetworkStatus
{
    Reachability reachability { Reachability::Unknown };
    bool link_up { false };             ///< 任一非回环网卡 up && running
    bool has_address { false };         ///< 活动网卡有 IPv4 地址
    bool has_default_route { false };
    bool internet_reachable { false };  ///< 仅 ProbeMode::Internet 时有效
    std::string iface;                  ///< 首个活动网卡名
    std::string address;                ///< 首个活动网卡 IPv4 地址
    std::string gateway;                ///< 默认网关（有默认路由时）
    std::string detail;                 ///< 人读判定原因（"链路未插"等）
};

/************************************************************************
 * @brief   网络可达性监控器（Qt QNetworkInformation 的轻量替代）
 * **********************************************************************
 * @remarks
 *          典型用法：
 *            yymw::NetworkInformation net;
 *            net.set_callback([](auto r, const auto& s) {
 *                std::cout << yymw::reachability_name(r) << std::endl;
 *            });
 *            net.start(1000);
 *            ...
 *            net.stop();
 *          探测顺序：枚举网卡 -> 判断链路 -> 判断地址 -> 默认路由 -> 外网
 *          TCP 探测（仅 Internet 模式）。默认每 1000 ms 一次，仅在
 *          Reachability 改变时回调。
 ************************************************************************/
class YYMW_API NetworkInformation
{
public:
    using Callback = std::function<void( Reachability, const NetworkStatus& )>;

    NetworkInformation();
    ~NetworkInformation();

    NetworkInformation( const NetworkInformation& )            = delete;
    NetworkInformation& operator=( const NetworkInformation& ) = delete;

    /************************************************************************
     * @brief   启动周期探测（立即探测一次）
     * @param   interval_ms 探测间隔，最小 100 ms
     * @return  true 启动成功或已在运行
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool start( int interval_ms = 1000 );

    /************************************************************************
     * @brief   停止探测并等待工作线程退出
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void stop();

    /************************************************************************
     * @brief   是否正在周期探测
     * @return  true 表示成功；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool is_running() const;

    /************************************************************************
     * @brief   立即刷新一次状态；变化时触发回调
     * @return  本次状态快照
     * **********************************************************************
     * @remarks
     ************************************************************************/
    NetworkStatus update();

    /************************************************************************
     * @brief   当前可达性等级
     * @return  返回 Reachability 类型的值
     * **********************************************************************
     * @remarks
     ************************************************************************/
    Reachability reachability() const;

    /************************************************************************
     * @brief   当前状态快照
     * @return  返回 NetworkStatus 类型的值
     * **********************************************************************
     * @remarks
     ************************************************************************/
    NetworkStatus status() const;

    /************************************************************************
     * @brief   链路是否 up（任一非回环网卡 up && running）
     * @return  true 表示成功；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool is_link_up() const;

    /************************************************************************
     * @brief   设置状态变化回调（工作线程调用，可传 nullptr 取消）
     * @param   cb
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_callback( Callback cb );

    /************************************************************************
     * @brief   设置外网探测模式（默认 None，只做链路级判定）
     * @param   mode
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_probe_mode( ProbeMode mode );

    /************************************************************************
     * @brief   设置外网探测目标，格式为 "host:port"（仅 Internet 模式生效）
     * @param   targets
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_probe_targets( std::vector<std::string> targets );

    /************************************************************************
     * @brief   设置单个探测目标的连接超时，最小 50 ms
     * @param   timeout_ms
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_probe_timeout_ms( int timeout_ms );

    /************************************************************************
     * @brief   调整周期探测间隔（运行中立即生效），最小 100 ms
     * @param   interval_ms
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_interval_ms( int interval_ms );

private:
    void loop();

    std::atomic<bool> run_ { false };
    std::atomic<int> interval_ms_ { 1000 };
    std::atomic<bool> poke_ { false };  // update() 触发立即探测一拍
    ProbeMode probe_mode_ { ProbeMode::None };
    std::vector<std::string> probe_targets_;
    int probe_timeout_ms_ { 500 };

    mutable std::mutex cb_m_;
    Callback cb_;
    mutable std::mutex st_m_;
    NetworkStatus last_;  // 上次快照（变化判定）

    std::thread worker_;
};

}  // namespace yymw
