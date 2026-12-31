/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 类型特征与 SFINAE 基础设施
 * @file    yypack_traits.h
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
 * - 移除 xpack 的类内 XPACK 标记路径，只保留类外声明路径：
 *   is_yypack_out<T> 由 YY_PACK_JSON 主宏全特化；
 * - 保留类型级自定义标记 is_yypack_xtype 与节点类型标记
 *   is_yypack_type_spec（后者预留给未来整棵树节点类型）；
 * - yy_enable_if 改用不带 std::enable_if typedef 写法的简版，
 *   位域成员取原始类型由 yy_bitfield_type 辅助分派；
 * - 命名空间由 xpack 改为 yypack，宏前缀同步改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_TRAITS_H
#define YY_YYPACK_TRAITS_H

#include <type_traits>

#include "yypack_config.h"

namespace yypack {

/************************************************************************
 * @brief   简易 enable_if（不依赖 std::enable_if 的 typedef 写法）
 ************************************************************************/
template <bool B, class T = void>
struct yy_enable_if
{
};

template <class T>
struct yy_enable_if<true, T>
{
    typedef T type;
};

/************************************************************************
 * @brief   类外声明标记：is_yypack_out<T> 由 YY_PACK_JSON 全特化
 ************************************************************************/
template <class T>
struct is_yypack_out
{
    static bool const value = false;
};

/************************************************************************
 * @brief   TOML 族独立声明标记：is_yypack_toml_out<T> 由 YY_PACK_TOML 全特化
 * **********************************************************************
 * @remarks
 * 与 is_yypack_out<T>（JSON/XML 族共用）独立：YY_PACK_TOML 声明的类型
 * 只被 TomlDecoder/TomlEncoder 识别，不会被 json_pack/xml_pack 驱动；
 * 反之亦然。同一类型若需同时支持 JSON 与 TOML，需分别声明两个宏。
 ************************************************************************/
template <class T>
struct is_yypack_toml_out
{
    static bool const value = false;
};

/************************************************************************
 * @brief   后端是否 TOML 编解码器（Writer / Node）
 * **********************************************************************
 * @remarks
 * 主模板为 false；TomlWriter / TomlNode 在各自头文件里特化为 true。
 * 用于同类型同时声明 JSON 与 TOML 两族时消解 encode/decode 重载歧义：
 * 仅 TOML 后端走 __yy_pack_toml_*_out，其余后端走 __yy_pack_*_out。
 ************************************************************************/
template <class Coder>
struct is_yypack_toml_coder
{
    static bool const value = false;
};

/************************************************************************
 * @brief   类型级自定义编解码标记（子类型自定义）
 ************************************************************************/
template <class T>
struct is_yypack_xtype
{
    static bool const value = false;
};

/************************************************************************
 * @brief   节点类型级自定义（预留给未来整棵树节点类型）
 ************************************************************************/
template <class CODER, class T>
struct is_yypack_type_spec
{
    static bool const value = false;
};

/************************************************************************
 * @brief   位域成员取原始类型辅助
 *          位域无法取地址/绑定引用，用 sizeof 分派到对应的整型
 ************************************************************************/
template <int N>
struct yy_size
{
    char value[ N ];
};

yy_size<1> yy_decltype_encode( char );
yy_size<2> yy_decltype_encode( signed char );
yy_size<3> yy_decltype_encode( unsigned char );
yy_size<4> yy_decltype_encode( short );
yy_size<5> yy_decltype_encode( unsigned short );
yy_size<6> yy_decltype_encode( int );
yy_size<7> yy_decltype_encode( unsigned int );
yy_size<8> yy_decltype_encode( long );
yy_size<9> yy_decltype_encode( unsigned long );
yy_size<10> yy_decltype_encode( long long );
yy_size<11> yy_decltype_encode( unsigned long long );

template <int N>
struct yy_decltype_decode
{
};

template <>
struct yy_decltype_decode<1>
{
    typedef char type;
};

template <>
struct yy_decltype_decode<2>
{
    typedef signed char type;
};

template <>
struct yy_decltype_decode<3>
{
    typedef unsigned char type;
};

template <>
struct yy_decltype_decode<4>
{
    typedef short type;
};

template <>
struct yy_decltype_decode<5>
{
    typedef unsigned short type;
};

template <>
struct yy_decltype_decode<6>
{
    typedef int type;
};

template <>
struct yy_decltype_decode<7>
{
    typedef unsigned int type;
};

template <>
struct yy_decltype_decode<8>
{
    typedef long type;
};

template <>
struct yy_decltype_decode<9>
{
    typedef unsigned long type;
};

template <>
struct yy_decltype_decode<10>
{
    typedef long long type;
};

template <>
struct yy_decltype_decode<11>
{
    typedef unsigned long long type;
};

/************************************************************************
 * @brief   禁止拷贝基类
 ************************************************************************/
class yy_noncopyable
{
public:
    yy_noncopyable() {}

    ~yy_noncopyable() {}

private:
    yy_noncopyable( const yy_noncopyable& )            = delete;
    yy_noncopyable& operator=( const yy_noncopyable& ) = delete;
};

}  // namespace yypack

#define yy_pack_decltype( T )                   \
    typename yypack::yy_decltype_decode<sizeof( \
        yypack::yy_decltype_encode( T ) )>::type

/************************************************************************
 * @brief   类型级自定义编解码的 SFINAE 约束
 ************************************************************************/
#define YYPACK_IS_XTYPE( Coder, T )                           \
    typename yypack::yy_enable_if<                            \
        yypack::is_yypack_xtype<T>::value                     \
            && !yypack::is_yypack_type_spec<Coder, T>::value, \
        bool>::type

/************************************************************************
 * @brief   YY_PACK_JSON 声明的结构体的 SFINAE 约束
 *          显式排除 xtype，保证 xtype 优先级更高
 ************************************************************************/
#define YYPACK_IS_XOUT( T )                                                  \
    typename yypack::yy_enable_if<yypack::is_yypack_out<T>::value            \
                                      && !yypack::is_yypack_xtype<T>::value, \
                                  bool>::type

/************************************************************************
 * @brief   YY_PACK_TOML 声明的结构体的 SFINAE 约束（TOML 族独立路径）
 ************************************************************************/
#define YYPACK_IS_TOML_XOUT( T )                                             \
    typename yypack::yy_enable_if<yypack::is_yypack_toml_out<T>::value       \
                                      && !yypack::is_yypack_xtype<T>::value, \
                                  bool>::type

#endif  // YY_YYPACK_TRAITS_H
