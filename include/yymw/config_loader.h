#pragma once

#include <string>

#include "yymw/config.h"
#include "yymw/export.h"

namespace yymw {

/************************************************************************
 * @brief 从 JSON 配置文件加载 Config
 *
 * 只需替换配置文件即可切换通信后端与参数，应用代码无需修改：
 *
 *   {
 *     "backend": "zenoh",              // zenoh | zmq | nng
 *     "connect_endpoint": "tcp/127.0.0.1:7447",
 *     "listen_endpoint": "",
 *     "uuid": "node-a",
 *     "reliability": "reliable",
 *     "peer_mode": false,
 *     "shm": {
 *       "mode": "auto",                // auto | native | external | disabled
 *       "threshold": 4096,
 *       "segment_size": 67108864,
 *       "max_chunk": 33554432,
 *       "alloc_mode": "oneshot",       // oneshot | pooled
 *       "pool_slot_size": 8388608,
 *       "pool_slot_count": 8
 *     }
 *   }
 *
 * 文件中未出现的字段保留 out 的原值（通常传 Config::create_default()）。
 * 支持 // 与块注释。
 *
 * @param path 配置文件路径
 * @param out  输入作为默认值，输出为合并后的配置
 * @param err  失败时写入错误描述
 * @return true 成功
 ************************************************************************/
YYMW_API bool load_config_file( const std::string& path,
                               Config& out,
                               std::string* err = nullptr );

}  // namespace yymw
