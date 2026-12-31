/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 数值类型特征：区分整型 / 浮点 / 有符号
 * @file    yypack_numeric.h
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
 * - numeric<T> 提供 value / is_integer / is_float / is_signed 四个静态特征，
 *   编解码器据此区分整型与浮点的字面量输出方式；
 * - 覆盖 char ~ long long、unsigned 变体及 float / double / long double；
 * - 命名空间由 xpack 改为 yypack，宏前缀同步改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_NUMERIC_H
#define YY_YYPACK_NUMERIC_H

namespace yypack {

template <class T>
struct numeric
{
    static bool const value      = false;
    static bool const is_integer = false;
    static bool const is_float   = false;
    static bool const is_signed  = false;
};

template <>
struct numeric<char>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = true;
};

template <>
struct numeric<signed char>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = true;
};

template <>
struct numeric<unsigned char>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = false;
};

template <>
struct numeric<short>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = true;
};

template <>
struct numeric<unsigned short>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = false;
};

template <>
struct numeric<int>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = true;
};

template <>
struct numeric<unsigned int>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = false;
};

template <>
struct numeric<long>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = true;
};

template <>
struct numeric<unsigned long>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = false;
};

template <>
struct numeric<long long>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = true;
};

template <>
struct numeric<unsigned long long>
{
    static bool const value      = true;
    static bool const is_integer = true;
    static bool const is_float   = false;
    static bool const is_signed  = false;
};

template <>
struct numeric<float>
{
    static bool const value      = true;
    static bool const is_integer = false;
    static bool const is_float   = true;
    static bool const is_signed  = false;
};

template <>
struct numeric<double>
{
    static bool const value      = true;
    static bool const is_integer = false;
    static bool const is_float   = true;
    static bool const is_signed  = false;
};

template <>
struct numeric<long double>
{
    static bool const value      = true;
    static bool const is_integer = false;
    static bool const is_float   = true;
    static bool const is_signed  = false;
};

}  // namespace yypack

#endif  // YY_YYPACK_NUMERIC_H
