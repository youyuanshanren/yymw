/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   从 JSON 配置文件加载 Config（yymw 标准配置格式 schema v1）
 * @file    config_loader.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <string>

#include "yymw/config.h"
#include "yymw/export.h"

namespace yymw {

/************************************************************************
 * @brief   从 JSON 配置文件加载 Config（yymw 标准配置格式 schema v1）
 * @param   path 配置文件路径
 * @param   out  输入作为默认值，输出为合并后的配置
 * @param   err  失败时写入错误描述
 * @return  true 成功
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 传输后端由编译期决定（CMake: YYMW_TRANSPORT=zenoh|nng），配置文件不含
 * backend，应用也不感知后端。本文件只描述传输参数：
 *   {
 *     "schema_version": 1,               // 缺省按 1；超过库支持上限则报错
 *     "node": {                          // 节点身份 / QoS（后端无关）
 *       "uuid": "node-a",
 *       "reliability": "reliable"        // reliable | best_effort
 *     },
 *     "transport": {                     // 连接参数（各后端按需取用）
 *       "connect_endpoint": "tcp/127.0.0.1:7447",
 *       "listen_endpoint": "",
 *       "peer_mode": false,
 *       "peer_listen_port": 7448,
 *       "connect_retry_ms": 30000,
 *       "multicast_interface": "",
 *       "rpc": { "listen_endpoint": "", "connect_endpoint": "" }
 *     },
 *     "shm": {                           // 共享内存
 *       "mode": "auto",                  // auto | native | external | disabled
 *       "threshold": 4096,
 *       "segment_size": 67108864,
 *       "max_chunk": 33554432,
 *       "alloc_mode": "oneshot",         // oneshot | pooled
 *       "pool_slot_size": 8388608,
 *       "pool_slot_count": 8
 *     },
 *     "chunked":   { "enabled": true, "threshold": 2048, "chunk_size": 1400 },
 *     "discovery": { "listen_endpoint": "tcp/0.0.0.0:7460", "peers": [], "lease_ms": 3000 }
 *   }
 * 兼容：早期把 uuid/connect_endpoint/... 直接放在顶层的扁平写法仍被接受，
 * 但分组写法（node{} / transport{}）为推荐标准，且优先级更高。
 * 文件中未出现的字段保留 out 的原值（通常传 Config::create_default()）。
 * 支持 // 与块注释。
 ************************************************************************/
YYMW_API bool load_config_file(const std::string& path, Config& out, std::string* err = nullptr);

}  // namespace yymw
