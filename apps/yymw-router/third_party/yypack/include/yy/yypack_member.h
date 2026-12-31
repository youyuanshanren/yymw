/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 公共成员注册表：一次登记成员，多族派生复用
 * @file    yypack_member.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-24
 * **********************************************************************
 * @remarks
 * 目的：一份成员列表同时驱动多个用途族，避免同一个结构体的成员在各族
 * 宏里重复书写。用法分两步：
 *
 *   1. 用 YY_PACK_MEMBERS 登记成员（唯一事实源，不产生任何族的能力）：
 *        YY_PACK_MEMBERS( DeviceConfig, id, name, channels );
 *
 *   2. 在各族自己的头文件里用派生宏，按需声明该族的默认能力：
 *        YY_PACK_TEXT_X( DeviceConfig );         // 等价 YY_PACK_TEXT
 *        YY_PACK_PRINT_X( DeviceConfig );        // 等价 YY_PACK_PRINT
 *        YY_PACK_JSON_X( DeviceConfig );         // 等价全 O 组的 YY_PACK_JSON
 *        YY_PACK_TOML_X( DeviceConfig );         // 等价全 O 组的 YY_PACK_TOML
 *        YY_PACK_STRUCT_STR_X( DeviceConfig );   // 等价 YY_PACK_STRUCT_STR
 *        YY_PACK_BUFFER_X( DeviceConfig );       // 等价 YY_PACK_BUFFER
 *        YY_PACK_STREAM_X( DeviceConfig );       // 等价 YY_PACK_STREAM
 *
 * 冲突规则（与现有宏保持一致）：
 *   - YY_PACK_MEMBERS 与各族完整宏互不冲突：登记表独立于各族 traits 容器；
 *   - 同族内 _X 宏与完整宏（含 MEMBER 宏）二选一：重复声明会因 traits
 *     特化重复而编译报错；
 *   - 派生能力只覆盖“普通成员”默认语义：不携带 FLAG / 别名 / 必填 /
 *     C 组自定义等成员级修饰；需要修饰时仍写该族的完整宏；
 *   - 成员顺序即登记顺序，各派生的族顺序一致。
 *
 * 实现说明：
 *   - MemberList<T> 存储最中立形态：std::tuple<PackField<MemberRef<T,
 * &T::M>>...>, 与 STRUCT_STR 族元素同型；
 *   - 各族 _X 宏通过 mapMemberFields 把该 tuple 逐元素转成自己族的元素类型
 *     （std::apply + 折叠表达式，纯 C++17），渲染器 / DataStream 零改动。
 ************************************************************************/
#pragma once

#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>

#include "yy/yypack_fields.h"

namespace yy {
namespace detail {

/************************************************************************
 * @brief   公共成员注册表（主模板为空，由 YY_PACK_MEMBERS 生成特化）
 * @tparam  T 目标结构体类型
 ************************************************************************/
template <typename T>
struct MemberList
{
};

/************************************************************************
 * @brief   是否已通过 YY_PACK_MEMBERS 登记成员
 * @tparam  T 待检查的类型
 ************************************************************************/
template <typename T>
struct is_yypack_members : std::false_type
{
};

/************************************************************************
 * @brief   把成员注册表按转换器映射为该族的字段 tuple
 * @tparam  T   已通过 YY_PACK_MEMBERS 登记的类型
 * @tparam  Fn  转换器类型，签名 Fn( const PackField<Ref>& ) -> 目标族字段项
 * @param   fn  转换器实例
 * @return  std::tuple<目标族字段项...>
 * **********************************************************************
 * @remarks
 * 展开完全在编译期完成：std::apply 逐元素调用 fn，输出顺序与登记顺序
 * 一致；fn 通常是各族头文件里的单元素转换函数（如 packFieldToText）。
 ************************************************************************/
template <typename T, typename Fn>
inline auto mapMemberFields( Fn&& fn )
{
    return std::apply( [ & ]( const auto&... f )
                       { return std::make_tuple( fn( f )... ); },
                       MemberList<T>::fields() );
}

/************************************************************************
 * @brief   成员注册表元素 → 二进制族字段项（BUFFER / STREAM 共用）
 * @tparam  Ref 成员引用类型
 * @param   f   成员注册表字段项（PackField）
 * @return  PackBinaryField（无自定义编解码，走默认二进制规则）
 ************************************************************************/
template <typename Ref>
inline PackBinaryField<Ref> binaryFieldFromMember( const PackField<Ref>& f )
{
    return PackBinaryField<Ref> { f.name, f.ref, nullptr, nullptr };
}

/************************************************************************
 * @brief   从成员注册表派生二进制族字段 tuple
 * @tparam  T 已通过 YY_PACK_MEMBERS 登记的类型
 * @return  std::tuple<PackBinaryField<Ref>...>
 ************************************************************************/
template <typename T>
inline auto deriveBinaryFields()
{
    return mapMemberFields<T>( []( const auto& f )
                               { return binaryFieldFromMember( f ); } );
}

}  // namespace detail
}  // namespace yy

//=============================================================================
// 公共成员注册宏：YY_PACK_MEMBERS
//=============================================================================

/************************************************************************
 * @brief   公共成员注册表元素项
 * @param   M 成员名
 ************************************************************************/
#define YY_PACK_MEMBERS_ITEM_O( M )                        \
    yy::detail::PackField<yy::detail::MemberRef<T, &T::M>> \
    {                                                      \
        #M, yy::detail::MemberRef<T, &T::M>                \
        {                                                  \
        }                                                  \
    }

/************************************************************************
 * @brief   MEMBERS 族 traits 声明（由 YY_PACK_MEMBERS 内部调用）
 * @param   TYPE    结构体类型名
 * @param   FIELDS  字段元数据表达式（逗号分隔的 PackField 项）
 * **********************************************************************
 * @remarks
 * 仅供 YY_PACK_MEMBERS 内部使用，不对外承诺语义。
 ************************************************************************/
#define YY_PACK_MEMBERS_DECLARE( TYPE, FIELDS )                 \
    template <>                                                 \
    struct yy::detail::MemberList<TYPE>                         \
    {                                                           \
        static constexpr auto fields()                          \
        {                                                       \
            using T = TYPE;                                     \
            return std::make_tuple( FIELDS );                   \
        }                                                       \
    };                                                          \
    template <>                                                 \
    struct yy::detail::is_yypack_members<TYPE> : std::true_type \
    {                                                           \
    };

/************************************************************************
 * @brief   登记结构体的成员列表（多族派生的公共母本）
 * @param   TYPE 结构体类型名（须在全局命名空间调用）
 * @param   ...  成员名列表（裸成员，最多 30 个，顺序即派生顺序）
 * **********************************************************************
 * @remarks
 * - 生成 yy::detail::MemberList<TYPE> 特化与 is_yypack_members<TYPE> 标记；
 * - 本宏只登记成员，不生成任何族的能力；派生按需调用各族 _X 宏；
 * - 与各族完整宏（YY_PACK_TEXT / YY_PACK_JSON 等）互不冲突：登记表是
 *   独立 traits，完整宏的成员级修饰（FLAG / 别名 / M / C 组）仍照常生效；
 * - 同一类型只能登记一次（重复登记会因特化重复而编译报错）；
 * - 建议在所有派生宏之前调用。
 *
 * 使用示例：
 *   struct DeviceConfig
 *   {
 *       int              id;
 *       std::string      name;
 *       std::vector<int> channels;
 *   };
 *   YY_PACK_MEMBERS( DeviceConfig, id, name, channels );
 *   YY_PACK_TEXT_X( DeviceConfig );
 *   YY_PACK_JSON_X( DeviceConfig );
 ************************************************************************/
#define YY_PACK_MEMBERS( TYPE, ... ) \
    YY_PACK_MEMBERS_DECLARE(         \
        TYPE, YY_PACK_FOREACH_ITEM( YY_PACK_MEMBERS_ITEM_O, __VA_ARGS__ ) )
