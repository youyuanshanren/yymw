/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   节点本体（DESIGN §2）：uuid、host_id、名称、配置、能力位、监听端点
 * @file    node_context.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <string>

#include "yymw/config.h"

namespace yymw {
namespace core {

/************************************************************************
 * @brief   节点本体上下文，持有节点身份与监听端点等信息
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct NodeContext
{
    std::string uuid_hex;        // 16B 节点标识（hex）
    std::string host_id;         // 共享内存域 ID
    std::string system_id;       // 逻辑系统 ID（空=取 host_id，DESIGN §18）
    std::string name;            // 节点名
    std::uint32_t caps     = 0;  // 能力位（kCap* ）
    std::uint16_t tcp_port = 0;  // 实际 TCP 监听端口（0=未启用）
    std::uint16_t udp_port = 0;  // 实际 UDP 绑定端口（0=未启用）
    std::string ipc_path;  // 本节点 UDS 绑定路径（空=未启用，经 HELLO 通告）
    std::string listen_ip = "0.0.0.0";
    std::uint32_t pid     = 0;

    const Config* config = nullptr;  // 指向 Middleware 生命周期内的配置

    /************************************************************************
     * @brief   从配置初始化节点上下文
     * @param   cfg 中间件配置
     * **********************************************************************
     * @remarks
     * uuid 为空则随机生成；host_id 由配置解析而来
     ************************************************************************/
    void init( const Config& cfg );
};

}  // namespace core
}  // namespace yymw
