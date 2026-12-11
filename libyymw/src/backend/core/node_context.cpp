/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自研 core 后端：node_context.cpp
 * @file    node_context.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "node_context.h"

#include <unistd.h>

#include "common.h"

namespace yymw {
namespace core {

void NodeContext::init( const Config& cfg )
{
    config = &cfg;
    if ( !cfg.uuid.empty() )
    {
        uuid_hex = cfg.uuid;
    }
    else
    {
        uuid_hex = Uuid::random().hex();
    }
    host_id = resolveHostId( cfg.discovery.host_id );
    // 逻辑系统 ID：配置缺省取 host_id（DESIGN §18，聚合多机为一个系统）
    system_id = cfg.node_role.system_id.empty() ? host_id
                                                : cfg.node_role.system_id;
    name    = cfg.node_name.empty() ? "node-" + uuid_hex.substr( 0, 8 )
                                    : cfg.node_name;
    pid     = static_cast<std::uint32_t>( ::getpid() );
    caps    = 0;  // M3 起按需置 kCapShm
}

}  // namespace core
}  // namespace yymw
