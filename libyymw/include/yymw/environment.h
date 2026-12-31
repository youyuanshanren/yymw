/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 运行时环境变量权威清单与统一应用入口
 * @file    environment.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * 环境变量只操作 Config 结构体，不依赖任何配置文件解析器。纯 C++ 结构体
 * 调用方可不调用 applyEnvironment()，库内部深层 getenv 兜底保持原行为。
 ************************************************************************/

#pragma once

#include <string>
#include <vector>

#include "yymw/config.h"
#include "yymw/export.h"

namespace yymw {

/************************************************************************
 * @brief   环境变量元数据
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * 公开头本身即环境变量文档：name/config_path/type/default_value/
 * platforms/scope/precedence/description 全部可查。
 ************************************************************************/
struct EnvironmentVariableInfo
{
    const char* name;
    const char* config_path;
    const char* type;
    const char* default_value;
    const char* platforms;
    const char* scope;
    const char* precedence;
    const char* description;
};

/************************************************************************
 * @brief   返回库运行时环境变量全量权威清单
 * @return  EnvironmentVariableInfo 列表
 * **********************************************************************
 * @remarks
 * 仅包含库运行时变量（6 个）；demo 旋钮（如 RVD_FANOUT）与打包期变量
 * （ANDROID_NDK 等）不进入本清单。
 ************************************************************************/
YYMW_API const std::vector<EnvironmentVariableInfo>& environmentVariables();

/************************************************************************
 * @brief   环境变量应用到 Config 的模式
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * FillMissing 为默认，保持“C++ 显式赋值/配置文件 > 环境变量 > 默认/OS 探测”
 * 的既有优先级；Override 仅在调用方显式指定时覆盖已有字段。
 ************************************************************************/
enum class EnvApplyMode
{
    FillMissing,  ///< 只填 Config 中未显式设置的字段
    Override      ///< 环境变量覆盖已有字段
};

/************************************************************************
 * @brief   按统一优先级把环境变量应用到 Config
 * @param   cfg      目标配置结构体
 * @param   mode     应用模式，默认 FillMissing
 * @param   warnings 可选，收集非法值等告警文本
 * @return  始终返回 true（环境变量无致命错误；告警通过 warnings 返回）
 * **********************************************************************
 * @remarks
 * 覆盖 6 个库运行时变量：
 *   YYMW_LOG、YYMW_HOST_ID、YYMW_REGISTRY_DIR、YYMW_IPC_DIR、
 *   YYMW_ENABLE_QNX_TYPED_MEM、YYMW_QNX_TYPED_MEM_PATH。
 ************************************************************************/
YYMW_API bool applyEnvironment( Config& cfg,
                                EnvApplyMode mode = EnvApplyMode::FillMissing,
                                std::vector<std::string>* warnings = nullptr );

}  // namespace yymw
