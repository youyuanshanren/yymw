/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw-router 进程配置解析（yypack JSON 宏 + 旧 schema 兼容）
 * @file    router_config.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * libyymw 只保留 Config 结构体 API；JSON 配置文件解析由 router 进程独立
 * 承担，解析结果仍是 yymw::Config，再交给 Middleware::initialize(cfg)。
 ************************************************************************/

#pragma once

#include <string>

#include "yymw/config.h"

/************************************************************************
 * @brief   从 JSON 文件加载并合并到 Config
 * @param   path 配置文件路径
 * @param   cfg  输入作为默认/预置值，输出为合并后的配置
 * @param   err  可选，致命错误（打不开/语法错误/schema_version 超限）
 * @return  true 表示加载成功；false 表示致命失败
 * **********************************************************************
 * @remarks
 * 支持 // 与块注释；缺失字段保留预置值；未知键忽略；
 * node{}/transport{}/qos{default,topics} 等旧 schema 兼容；
 * 非法枚举保留原值；段/字段级错误 P1 隔离（告警并继续）。
 ************************************************************************/
bool loadRouterConfigFile( const std::string& path,
                           yymw::Config& cfg,
                           std::string* err = nullptr );
