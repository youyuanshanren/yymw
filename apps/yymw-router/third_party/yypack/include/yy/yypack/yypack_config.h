/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 配置扩展点：编译期能力开关
 * @file    yypack_config.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-18
 * **********************************************************************
 * @remarks
 * 本文件移植自 xpack（https://github.com/xyz347/xpack），按 Apache License 2.0
 * 使用，原始版权与许可声明保留如下（完整许可文本见
 * libyytools/include/yy/3rd/xpack/LICENSE）：
 *
 *   Copyright (C) 2021 Duowan Inc. All rights reserved.
 *   Licensed under the Apache License, Version 2.0 (the "License");
 *   you may not use this file except in compliance with the License.
 *   You may obtain a copy of the License at
 *       http://www.apache.org/licenses/LICENSE-2.0
 *   Unless required by applicable law or agreed to in writing, software
 *   distributed under the License is distributed on an "AS IS" BASIS,
 *   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *   See the License for the specific language governing permissions and
 *   limitations under the License.
 *
 * 移植改动：
 * - 保留 xpack 的配置扩展点结构，仅保留 YYPACK_SUPPORT_CXX0X 一项；
 * - yytools 基线为 C++17，CXX0X 能力恒开启，不提供降级开关；
 * - 宏前缀由 XPACK_ 统一改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_CONFIG_H
#define YY_YYPACK_CONFIG_H

#ifndef YYPACK_SUPPORT_CXX0X
#define YYPACK_SUPPORT_CXX0X 1
#endif

#endif  // YY_YYPACK_CONFIG_H
