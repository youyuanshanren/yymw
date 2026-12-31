/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 主宏：YY_PACK_JSON 类外声明结构体的编解码入口
 * @file    yypack_macro.h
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
 * 用法：
 *   struct Point { int x; int y; };
 *   YY_PACK_JSON( Point, O(x, y) );   // 须在全局命名空间调用
 *
 * 派生用法（成员已通过 YY_PACK_MEMBERS 登记时，无需重复写成员列表）：
 *   YY_PACK_JSON_X( Point );          // 等价于全部成员的 O 组声明
 *   YY_PACK_TOML_X( Point );          // 同上，TOML 族
 *
 * 独立性：
 * - 本宏**可独立使用**，不依赖任何其他宏（派生用法除外，需先
 *   YY_PACK_MEMBERS 登记）；
 * - 本族的 FLAG（F(OE) / F(EN) / F(SL) / M / A / I / B / C）**只在本族内
 *   有效**：TEXT / PRINT / BUFFER / STREAM 族各自使用自己的分组语法，
 *   不识别、也不解析 JSON 的这些修饰（各族元数据容器彼此独立）。
 *
 * 移植改动：
 * - 只保留类外声明路径（xpack 的类内 XPACK 宏路径已移除），
 *   主宏名由 XPACK_OUT 改为 YY_PACK_JSON；
 * - 生成的 __yy_pack_encode_out / __yy_pack_decode_out 与具体后端解耦，
 *   可被 YYEncoder<Writer> / YYDecoder<Node> 驱动；
 * - 成员分组沿用 xpack 语义：X / O 普通、F 带 FLAG、M 必填、A 带别名、
 *   B 位域、I 继承基类、C 自定义编解码、E 枚举；
 * - 命名空间由 xpack 改为 yypack，宏前缀同步改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_MACRO_H
#define YY_YYPACK_MACRO_H

#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "yypack_config.h"
#include "yypack_expand.h"
#include "yypack_extend.h"
#include "yypack_traits.h"

#include "yy/yypack_member.h"

namespace yypack {
namespace detail {
}  // namespace detail
}  // namespace yypack

/************************************************************************
 * @brief   字段 FLAG 展开辅助
 ************************************************************************/
#define YYPACK_EXPAND_FLAG_F( ... ) \
    int __yy_pack_flag =            \
        0 YY_PACK_N2( YY_PACK_L2, YYPACK_ACT_FLAG, 0, __VA_ARGS__ );
#define YYPACK_ACT_FLAG( ARG, F ) | YY_PACK_FLAG_##F

/************************************************************************
 * @brief   解码动作（类外声明，成员级 FLAG 在 __yy_pack_ext 中）
 ************************************************************************/
#define YYPACK_DECODE_ACT_O( ARG, M ) \
    __yy_explicit_names.insert( #M ); \
    __yy_pack_ret |=                  \
        __yy_pack_obj.decode( #M, __yy_pack_self.M, &__yy_pack_ext );

#define YYPACK_DECODE_ACT_C( CUSTOM, M ) \
    __yy_explicit_names.insert( #M );    \
    __yy_pack_ret |= CUSTOM##_decode(    \
        __yy_pack_obj, __yy_pack_self, #M, __yy_pack_self.M, &__yy_pack_ext );

#define YYPACK_DECODE_ACT_E( ARG, M ) YYPACK_DECODE_ACT_O( ARG, M )

#define YYPACK_DECODE_ACT_A( ARG, M, NAME )                                    \
    {                                                                          \
        static yypack::Alias __yy_pack_alias( #M, NAME );                      \
        yypack::Extend __yy_pack_ext( __yy_pack_flag, &__yy_pack_alias );      \
        const char* __new_name = __yy_pack_alias.Name( __yy_pack_obj.Name() ); \
        __yy_explicit_names.insert( #M );                                      \
        __yy_pack_ret |= __yy_pack_obj.decode(                                 \
            __new_name, __yy_pack_self.M, &__yy_pack_ext );                    \
    }

#define YYPACK_DECODE_ACT_I( ARG, P )                                \
    {                                                                \
        yypack::Extend __yy_pack_tmp_ext( 0, nullptr );              \
        __yy_pack_tmp_ext.ctrl_flag |= YY_PACK_CTRL_FLAG_INHERIT;    \
        __yy_pack_ret |= __yy_pack_obj.decode(                       \
            static_cast<P&>( __yy_pack_self ), &__yy_pack_tmp_ext ); \
    }

#define YYPACK_DECODE_ACT_B( ARG, B )                                  \
    {                                                                  \
        yy_pack_decltype( __yy_pack_self.B ) __yy_pack_tmp = 0;        \
        __yy_explicit_names.insert( #B );                              \
        const bool __yy_pack_ok =                                      \
            __yy_pack_obj.decode( #B, __yy_pack_tmp, &__yy_pack_ext ); \
        __yy_pack_ret |= __yy_pack_ok;                                 \
        if ( __yy_pack_ok )                                            \
        {                                                              \
            __yy_pack_self.B = __yy_pack_tmp;                          \
        }                                                              \
    }

/************************************************************************
 * @brief   编码动作
 ************************************************************************/
#define YYPACK_ENCODE_ACT_O( ARG, M ) \
    __yy_explicit_names.insert( #M ); \
    __yy_pack_ret |=                  \
        __yy_pack_obj.encode( #M, __yy_pack_self.M, &__yy_pack_ext );

#define YYPACK_ENCODE_ACT_C( CUSTOM, M ) \
    __yy_explicit_names.insert( #M );    \
    __yy_pack_ret |= CUSTOM##_encode(    \
        __yy_pack_obj, __yy_pack_self, #M, __yy_pack_self.M, &__yy_pack_ext );

#define YYPACK_ENCODE_ACT_E( ARG, M ) YYPACK_ENCODE_ACT_O( ARG, M )

#define YYPACK_ENCODE_ACT_A( ARG, M, NAME )                                    \
    {                                                                          \
        static yypack::Alias __yy_pack_alias( #M, NAME );                      \
        yypack::Extend __yy_pack_ext( __yy_pack_flag, &__yy_pack_alias );      \
        const char* __new_name = __yy_pack_alias.Name( __yy_pack_obj.Name() ); \
        __yy_explicit_names.insert( #M );                                      \
        __yy_pack_ret |= __yy_pack_obj.encode(                                 \
            __new_name, __yy_pack_self.M, &__yy_pack_ext );                    \
    }

#define YYPACK_ENCODE_ACT_I( ARG, P )                                      \
    {                                                                      \
        yypack::Extend __yy_pack_tmp_ext( 0, nullptr );                    \
        __yy_pack_tmp_ext.ctrl_flag |= YY_PACK_CTRL_FLAG_INHERIT;          \
        __yy_pack_ret |=                                                   \
            __yy_pack_obj.encode( nullptr,                                 \
                                  static_cast<const P&>( __yy_pack_self ), \
                                  &__yy_pack_tmp_ext );                    \
    }

#define YYPACK_ENCODE_ACT_B( ARG, B )                                  \
    {                                                                  \
        auto __yy_pack_tmp = __yy_pack_self.B;                         \
        __yy_explicit_names.insert( #B );                              \
        __yy_pack_ret |=                                               \
            __yy_pack_obj.encode( #B, __yy_pack_tmp, &__yy_pack_ext ); \
    }

/************************************************************************
 * @brief   L1/L2 分组展开
 ************************************************************************/
// ======== DECODE ========
#define YY_PACK_L1_DECODE( x ) { YY_PACK_L1_DECODE_##x }

#define YY_PACK_L1_DECODE_X( FLAG, ... )                                    \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_DECODE_ACT_O, 0, __VA_ARGS__ )

#define YY_PACK_L1_DECODE_E( FLAG, ... )                                    \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_DECODE_ACT_E, 0, __VA_ARGS__ )

#define YY_PACK_L1_DECODE_B( FLAG, ... )                                    \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_DECODE_ACT_B, 0, __VA_ARGS__ )

#define YY_PACK_L1_DECODE_AF( FLAG, ... ) \
    YYPACK_EXPAND_FLAG_##FLAG YY_PACK_N2( \
        YY_PACK_L2_2, YYPACK_DECODE_ACT_A, 0, __VA_ARGS__ )

#define YY_PACK_L1_DECODE_C( CUSTOM, FLAG, ... )                            \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_DECODE_ACT_C, CUSTOM, __VA_ARGS__ )

#define YY_PACK_L1_DECODE_O( ... ) YY_PACK_L1_DECODE_X( F( 0 ), __VA_ARGS__ )
#define YY_PACK_L1_DECODE_M( ... ) YY_PACK_L1_DECODE_X( F( M ), __VA_ARGS__ )
#define YY_PACK_L1_DECODE_A( ... ) YY_PACK_L1_DECODE_AF( F( 0 ), __VA_ARGS__ )

#define YY_PACK_L1_DECODE_I( ... ) \
    YY_PACK_N2( YY_PACK_L2, YYPACK_DECODE_ACT_I, 0, __VA_ARGS__ )

// ======== ENCODE ========
#define YY_PACK_L1_ENCODE( x ) { YY_PACK_L1_ENCODE_##x }

#define YY_PACK_L1_ENCODE_X( FLAG, ... )                                    \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_ENCODE_ACT_O, 0, __VA_ARGS__ )

#define YY_PACK_L1_ENCODE_E( FLAG, ... )                                    \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_ENCODE_ACT_E, 0, __VA_ARGS__ )

#define YY_PACK_L1_ENCODE_B( FLAG, ... )                                    \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_ENCODE_ACT_B, 0, __VA_ARGS__ )

#define YY_PACK_L1_ENCODE_AF( FLAG, ... ) \
    YYPACK_EXPAND_FLAG_##FLAG YY_PACK_N2( \
        YY_PACK_L2_2, YYPACK_ENCODE_ACT_A, 0, __VA_ARGS__ )

#define YY_PACK_L1_ENCODE_C( CUSTOM, FLAG, ... )                            \
    YYPACK_EXPAND_FLAG_##FLAG yypack::Extend __yy_pack_ext( __yy_pack_flag, \
                                                            nullptr );      \
    YY_PACK_N2( YY_PACK_L2, YYPACK_ENCODE_ACT_C, CUSTOM, __VA_ARGS__ )

#define YY_PACK_L1_ENCODE_O( ... ) YY_PACK_L1_ENCODE_X( F( 0 ), __VA_ARGS__ )
#define YY_PACK_L1_ENCODE_M( ... ) YY_PACK_L1_ENCODE_X( F( M ), __VA_ARGS__ )
#define YY_PACK_L1_ENCODE_A( ... ) YY_PACK_L1_ENCODE_AF( F( 0 ), __VA_ARGS__ )

#define YY_PACK_L1_ENCODE_I( ... ) \
    YY_PACK_N2( YY_PACK_L2, YYPACK_ENCODE_ACT_I, 0, __VA_ARGS__ )

/************************************************************************
 * @brief   生成 encode_out / decode_out 函数的起始部分
 ************************************************************************/
#define YYPACK_DECODE_BEGIN_OUT( NAME )                               \
    template <typename __YY_DOC>                                      \
    bool __yy_pack_decode_out( __YY_DOC& __yy_pack_obj,               \
                               NAME& __yy_pack_self,                  \
                               const yypack::Extend* __yy_pack_extp ) \
    {                                                                 \
        (void)__yy_pack_obj;                                          \
        (void)__yy_pack_self;                                         \
        (void)__yy_pack_extp;                                         \
        bool __yy_pack_ret = false;                                   \
        std::set<std::string> __yy_explicit_names;                    \
        (void)__yy_explicit_names;

#define YYPACK_ENCODE_BEGIN_OUT( NAME )                               \
    template <typename __YY_DOC>                                      \
    bool __yy_pack_encode_out( __YY_DOC& __yy_pack_obj,               \
                               const NAME& __yy_pack_self,            \
                               const yypack::Extend* __yy_pack_extp ) \
    {                                                                 \
        (void)__yy_pack_obj;                                          \
        (void)__yy_pack_self;                                         \
        (void)__yy_pack_extp;                                         \
        bool __yy_pack_ret = false;                                   \
        std::set<std::string> __yy_explicit_names;                    \
        (void)__yy_explicit_names;

/************************************************************************
 * @brief   TOML 族：生成 __yy_pack_toml_decode_out / __yy_pack_toml_encode_out
 * **********************************************************************
 * @remarks
 * 与 YYPACK_DECODE_BEGIN_OUT / YYPACK_ENCODE_BEGIN_OUT 对称，但函数名
 * 带 _toml 后缀，避免与 JSON 族的 __yy_pack_*_out 冲突；同一类型可同时
 * 声明 YY_PACK_JSON 与 YY_PACK_TOML，两套编解码函数互不干扰。
 ************************************************************************/
#define YYPACK_TOML_DECODE_BEGIN_OUT( NAME )                               \
    template <typename __YY_DOC>                                           \
    bool __yy_pack_toml_decode_out( __YY_DOC& __yy_pack_obj,               \
                                    NAME& __yy_pack_self,                  \
                                    const yypack::Extend* __yy_pack_extp ) \
    {                                                                      \
        (void)__yy_pack_obj;                                               \
        (void)__yy_pack_self;                                              \
        (void)__yy_pack_extp;                                              \
        bool __yy_pack_ret = false;                                        \
        std::set<std::string> __yy_explicit_names;                         \
        (void)__yy_explicit_names;

#define YYPACK_TOML_ENCODE_BEGIN_OUT( NAME )                               \
    template <typename __YY_DOC>                                           \
    bool __yy_pack_toml_encode_out( __YY_DOC& __yy_pack_obj,               \
                                    const NAME& __yy_pack_self,            \
                                    const yypack::Extend* __yy_pack_extp ) \
    {                                                                      \
        (void)__yy_pack_obj;                                               \
        (void)__yy_pack_self;                                              \
        (void)__yy_pack_extp;                                              \
        bool __yy_pack_ret = false;                                        \
        std::set<std::string> __yy_explicit_names;                         \
        (void)__yy_explicit_names;

/************************************************************************
 * @brief   类外编解码声明主宏
 * @param   NAME 结构体类型名（须在全局命名空间调用）
 * @param   ... O/M/X/A/AF/I/B/C/E 分组列表
 ************************************************************************/
#define YY_PACK_JSON( NAME, ... )                           \
    namespace yypack {                                      \
    template <>                                             \
    struct is_yypack_out<NAME>                              \
    {                                                       \
        static bool const value = true;                     \
    };                                                      \
    YYPACK_DECODE_BEGIN_OUT( NAME )                         \
    YY_PACK_N( YY_PACK_L1, YY_PACK_L1_DECODE, __VA_ARGS__ ) \
    return __yy_pack_ret;                                   \
    }                                                       \
    YYPACK_ENCODE_BEGIN_OUT( NAME )                         \
    YY_PACK_N( YY_PACK_L1, YY_PACK_L1_ENCODE, __VA_ARGS__ ) \
    return __yy_pack_ret;                                   \
    }                                                       \
    }

/************************************************************************
 * @brief   TOML 族类外编解码声明主宏
 * @param   NAME 结构体类型名（须在全局命名空间调用）
 * @param   ... O/M/X/A/AF/I/B/C/E 分组列表（与 YY_PACK_JSON 同语法）
 * **********************************************************************
 * @remarks
 * - 与 YY_PACK_JSON 独立：特化 is_yypack_toml_out<T>（非 is_yypack_out），
 *   生成 __yy_pack_toml_decode_out / __yy_pack_toml_encode_out（非
 *   __yy_pack_*_out）；同一类型可同时声明 YY_PACK_JSON 与 YY_PACK_TOML，
 *   两套编解码函数互不干扰、各自独立驱动；
 * - 分组语法（O/X(F)/M/A/AF/I/B/C/E）与 FLAG（OE/EN/M/SL）与 JSON 族
 *   完全一致，复用 YYPACK_DECODE_ACT_* / YYPACK_ENCODE_ACT_* 展开逻辑。
 *
 * 使用示例：
 *   struct DeviceConfig { int id; std::string name; };
 *   YY_PACK_TOML( DeviceConfig, O(id), O(name) );
 *   std::string text = yypack::toml_pack::encode( cfg );
 ************************************************************************/
#define YY_PACK_TOML( NAME, ... )                           \
    namespace yypack {                                      \
    template <>                                             \
    struct is_yypack_toml_out<NAME>                         \
    {                                                       \
        static bool const value = true;                     \
    };                                                      \
    YYPACK_TOML_DECODE_BEGIN_OUT( NAME )                    \
    YY_PACK_N( YY_PACK_L1, YY_PACK_L1_DECODE, __VA_ARGS__ ) \
    return __yy_pack_ret;                                   \
    }                                                       \
    YYPACK_TOML_ENCODE_BEGIN_OUT( NAME )                    \
    YY_PACK_N( YY_PACK_L1, YY_PACK_L1_ENCODE, __VA_ARGS__ ) \
    return __yy_pack_ret;                                   \
    }                                                       \
    }

/************************************************************************
 * @brief   由成员注册表派生 JSON 族能力（不重复写成员列表）
 * @param   NAME 结构体类型名（须在全局命名空间调用）
 * **********************************************************************
 * @remarks
 * - 需先调用 YY_PACK_MEMBERS( NAME, ... )（见 yy/yypack_member.h）；
 * - 等价于 YY_PACK_JSON( NAME, O(m1), O(m2), ... )：按登记顺序生成
 *   __yy_pack_encode_out / __yy_pack_decode_out，全部成员为普通 O 组语义；
 * - 生成的函数与后端解耦，XML 族（xml_pack）同样可直接驱动；
 * - 与 YY_PACK_JSON 二选一（重复声明会因 is_yypack_out 特化 / 函数定义
 *   重复而编译报错）；
 * - 不携带 FLAG / 别名 / M 必填 / B 位域 / I 继承 / C 自定义等修饰；
 *   需要时仍用 YY_PACK_JSON。
 *
 * 使用示例：
 *   YY_PACK_MEMBERS( DeviceConfig, id, name, channels );
 *   YY_PACK_JSON_X( DeviceConfig );
 ************************************************************************/
#define YY_PACK_JSON_X( NAME )                                           \
    namespace yypack {                                                   \
    template <>                                                          \
    struct is_yypack_out<NAME>                                           \
    {                                                                    \
        static bool const value = true;                                  \
    };                                                                   \
    template <typename __YY_DOC>                                         \
    bool __yy_pack_decode_out( __YY_DOC& __yy_pack_obj,                  \
                               NAME& __yy_pack_self,                     \
                               const yypack::Extend* __yy_pack_extp )    \
    {                                                                    \
        (void)__yy_pack_obj;                                             \
        (void)__yy_pack_self;                                            \
        (void)__yy_pack_extp;                                            \
        bool __yy_pack_ret = false;                                      \
        yypack::Extend __yy_pack_ext( 0, nullptr );                      \
        (void)__yy_pack_ext;                                             \
        yy::detail::forEachField(                                        \
            yy::detail::MemberList<NAME>::fields(),                      \
            [ & ]( const char* __yy_pack_name, auto __yy_pack_ptr )      \
            {                                                            \
                __yy_pack_ret |=                                         \
                    __yy_pack_obj.decode( __yy_pack_name,                \
                                          __yy_pack_self.*__yy_pack_ptr, \
                                          &__yy_pack_ext );              \
            } );                                                         \
        return __yy_pack_ret;                                            \
    }                                                                    \
    template <typename __YY_DOC>                                         \
    bool __yy_pack_encode_out( __YY_DOC& __yy_pack_obj,                  \
                               const NAME& __yy_pack_self,               \
                               const yypack::Extend* __yy_pack_extp )    \
    {                                                                    \
        (void)__yy_pack_obj;                                             \
        (void)__yy_pack_self;                                            \
        (void)__yy_pack_extp;                                            \
        bool __yy_pack_ret = false;                                      \
        yypack::Extend __yy_pack_ext( 0, nullptr );                      \
        (void)__yy_pack_ext;                                             \
        yy::detail::forEachField(                                        \
            yy::detail::MemberList<NAME>::fields(),                      \
            [ & ]( const char* __yy_pack_name, auto __yy_pack_ptr )      \
            {                                                            \
                __yy_pack_ret |=                                         \
                    __yy_pack_obj.encode( __yy_pack_name,                \
                                          __yy_pack_self.*__yy_pack_ptr, \
                                          &__yy_pack_ext );              \
            } );                                                         \
        return __yy_pack_ret;                                            \
    }                                                                    \
    }

/************************************************************************
 * @brief   由成员注册表派生 TOML 族能力（不重复写成员列表）
 * @param   NAME 结构体类型名（须在全局命名空间调用）
 * **********************************************************************
 * @remarks
 * - 需先调用 YY_PACK_MEMBERS( NAME, ... )（见 yy/yypack_member.h）；
 * - 等价于 YY_PACK_TOML( NAME, O(m1), O(m2), ... )：按登记顺序生成
 *   __yy_pack_toml_encode_out / __yy_pack_toml_decode_out，全部成员为
 *   普通 O 组语义；
 * - 与 YY_PACK_TOML 二选一（重复声明会因 is_yypack_toml_out 特化 /
 *   函数定义重复而编译报错）；
 * - 不携带 FLAG / 别名 / M 必填 / B 位域 / I 继承 / C 自定义等修饰；
 *   需要时仍用 YY_PACK_TOML。
 *
 * 使用示例：
 *   YY_PACK_MEMBERS( DeviceConfig, id, name, channels );
 *   YY_PACK_TOML_X( DeviceConfig );
 ************************************************************************/
#define YY_PACK_TOML_X( NAME )                                             \
    namespace yypack {                                                     \
    template <>                                                            \
    struct is_yypack_toml_out<NAME>                                        \
    {                                                                      \
        static bool const value = true;                                    \
    };                                                                     \
    template <typename __YY_DOC>                                           \
    bool __yy_pack_toml_decode_out( __YY_DOC& __yy_pack_obj,               \
                                    NAME& __yy_pack_self,                  \
                                    const yypack::Extend* __yy_pack_extp ) \
    {                                                                      \
        (void)__yy_pack_obj;                                               \
        (void)__yy_pack_self;                                              \
        (void)__yy_pack_extp;                                              \
        bool __yy_pack_ret = false;                                        \
        yypack::Extend __yy_pack_ext( 0, nullptr );                        \
        (void)__yy_pack_ext;                                               \
        yy::detail::forEachField(                                          \
            yy::detail::MemberList<NAME>::fields(),                        \
            [ & ]( const char* __yy_pack_name, auto __yy_pack_ptr )        \
            {                                                              \
                __yy_pack_ret |=                                           \
                    __yy_pack_obj.decode( __yy_pack_name,                  \
                                          __yy_pack_self.*__yy_pack_ptr,   \
                                          &__yy_pack_ext );                \
            } );                                                           \
        return __yy_pack_ret;                                              \
    }                                                                      \
    template <typename __YY_DOC>                                           \
    bool __yy_pack_toml_encode_out( __YY_DOC& __yy_pack_obj,               \
                                    const NAME& __yy_pack_self,            \
                                    const yypack::Extend* __yy_pack_extp ) \
    {                                                                      \
        (void)__yy_pack_obj;                                               \
        (void)__yy_pack_self;                                              \
        (void)__yy_pack_extp;                                              \
        bool __yy_pack_ret = false;                                        \
        yypack::Extend __yy_pack_ext( 0, nullptr );                        \
        (void)__yy_pack_ext;                                               \
        yy::detail::forEachField(                                          \
            yy::detail::MemberList<NAME>::fields(),                        \
            [ & ]( const char* __yy_pack_name, auto __yy_pack_ptr )        \
            {                                                              \
                __yy_pack_ret |=                                           \
                    __yy_pack_obj.encode( __yy_pack_name,                  \
                                          __yy_pack_self.*__yy_pack_ptr,   \
                                          &__yy_pack_ext );                \
            } );                                                           \
        return __yy_pack_ret;                                              \
    }                                                                      \
    }

#endif  // YY_YYPACK_MACRO_H
