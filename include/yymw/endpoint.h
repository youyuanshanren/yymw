/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   端点解析（DESIGN §3.3）
 * @file    endpoint.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <string>

#include "yymw/export.h"
#include "yymw/types.h"

namespace yymw {

/************************************************************************
 * @brief   端点解析（DESIGN §3.3）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 支持格式：
 *   tcp/192.168.42.1:7447
 *   udp/192.168.42.1:7448
 *   mcast/239.255.0.1:7400@if=eth0       （@if= 可省略，或用 |iface=）
 *   bcast/192.168.42.255:7400
 *   ipc//tmp/yymw.sock                    （路径以 / 开头，紧跟 ipc/）
 *   shm/domain0
 * 解析失败返回 ok()==false，kind()==Unknown。
 ************************************************************************/
struct YYMW_API Endpoint
{
    TransportKind kind = TransportKind::Unknown;
    std::string host;      ///< 主机/IP/组播组/shm 域名（ipc 时为空）
    std::uint16_t port = 0;
    std::string iface;     ///< 组播/广播绑定的网卡 IP 或名字（可空）
    std::string path;      ///< ipc socket 路径（可空）

    [[nodiscard]] bool ok() const noexcept { return kind != TransportKind::Unknown; }

    /// 解析端点字符串；失败时 kind 置 Unknown。
    static Endpoint parse(const std::string& text);

    /// 回写为字符串（诊断/通告用）。
    [[nodiscard]] std::string to_string() const;
};

}  // namespace yymw
