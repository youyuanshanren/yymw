/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   访问控制（DESIGN §12）。三维度：节点名（尾部
 * *）、IP/CIDR、topic（通配符）。
 * @file    acl_engine.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 访问控制（DESIGN §12）。三维度：节点名（尾部 *）、IP/CIDR、topic（通配符）。
// 判定顺序：deny 优先于 allow；allow 非空时默认拒绝名单外。
#include <cstdint>
#include <string>
#include <vector>

#include "yymw/acl.h"

namespace yymw {
namespace core {

class AclEngine
{
public:
    AclEngine() = default;

    explicit AclEngine( const AclConfig& cfg ) { configure( cfg ); }

    void configure( const AclConfig& cfg );

    [[nodiscard]] bool empty() const
    {
        return !has_node_ && !has_cidr_ && !has_topic_;
    }

    // 各维度：true=放行，false=拒绝。
    bool allow_node( const std::string& name ) const;
    bool allow_peer_ip( const std::string& ip ) const;
    bool allow_topic( const std::string& topic ) const;

    // 组合便捷判定
    bool allow_peer( const std::string& name, const std::string& ip ) const;

    // 供单测：CIDR 与通配匹配的原语
    static bool ip_in_cidr( const std::string& ip, const std::string& cidr );
    static bool wildcard_match( const std::string& pattern,
                                const std::string& text );

private:
    AclConfig cfg_;
    bool has_node_  = false;
    bool has_cidr_  = false;
    bool has_topic_ = false;
};

}  // namespace core
}  // namespace yymw
