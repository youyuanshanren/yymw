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
 * @brief   从 JSON 配置文件加载并合并 Config
 * @param   path 配置文件路径
 * @param   out 输入时作为默认值，输出时为合并后的配置
 * @param   err 可选输出参数，失败时写入错误描述
 * @return  true 表示加载成功；false 表示失败
 * **********************************************************************
 * @remarks
 * 采用 yymw 标准配置格式 schema v1，传输后端由编译期决定（CMake
 * YYMW_TRANSPORT=zenoh|nng），配置文件不含 backend 字段
 * 支持 node/transport/shm/chunked/discovery 分组字段；schema_version 缺省为
 * 1，超过库支持上限则报错
 * 兼容早期把字段直接放在顶层的扁平写法，但分组写法优先级更高
 * 文件中未出现的字段保留 out 的原值，通常传入 Config::create_default()
 * 配置文件支持 // 单行注释与块注释
 ************************************************************************/
YYMW_API bool load_config_file( const std::string& path,
                                Config& out,
                                std::string* err = nullptr );

}  // namespace yymw
