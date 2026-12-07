/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   访问控制配置（DESIGN §12）
 * @file    acl.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <string>
#include <vector>

namespace yymw {

/************************************************************************
 * @brief   访问控制配置（DESIGN §12）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 三个维度：节点名（通配符）、IP/CIDR、topic（通配符），各有 allow/deny。
 * 判定顺序：deny 优先于 allow；allow 非空时默认拒绝不在名单内者。
 ************************************************************************/
struct AclConfig
{
    std::vector<std::string> allow_nodes;  ///< 节点名白名单（支持尾部 `*`）
    std::vector<std::string> deny_nodes;   ///< 节点名黑名单
    std::vector<std::string>
        allow_cidrs;  ///< 来源 IP/CIDR 白名单（如 192.168.42.0/24）
    std::vector<std::string> deny_cidrs;    ///< 来源 IP/CIDR 黑名单
    std::vector<std::string> allow_topics;  ///< topic 白名单（通配符表达式）
    std::vector<std::string> deny_topics;   ///< topic 黑名单（通配符表达式）

    /************************************************************************
     * @brief   判断访问控制配置是否为空（所有白名单与黑名单均未配置）
     * @return  true 表示节点名、IP/CIDR、topic 三个维度的 allow/deny
     * 列表均为空；false 表示至少配置了一项
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool empty() const noexcept
    {
        return allow_nodes.empty() && deny_nodes.empty() && allow_cidrs.empty()
               && deny_cidrs.empty() && allow_topics.empty()
               && deny_topics.empty();
    }
};

}  // namespace yymw
