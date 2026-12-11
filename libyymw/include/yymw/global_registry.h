/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   本机全局注册表节点信息（DESIGN §9.2 只读遍历）
 * @file    global_registry.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace yymw {

/************************************************************************
 * @brief   本机全局注册表节点信息（DESIGN §9.2 只读遍历）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 通过共享内存全局注册表枚举本机存活节点。Middleware::localNodes()
 * 返回该列表。
 ************************************************************************/
struct LocalNodeInfo
{
    std::string node_id;
    std::string name;
    std::uint64_t pid = 0;
    std::string host_id;
    std::uint64_t last_heartbeat_ms = 0;      ///< 单调时钟毫秒
    std::uint32_t caps = 0;  ///< HELLO 能力位（kCapShm/kCapRouter/...）
    bool has_shm       = false;  ///< 能力位：共享内存
    std::uint16_t ctrl_port =
        0;  ///< TCP 控制面监听端口（0=未监听，无法被直连）
    std::vector<std::string> publish_topics;
    std::vector<std::string> subscribe_topics;
    std::string metadata;
};

}  // namespace yymw
