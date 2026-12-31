/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 共享底层：字段描述符、字段遍历、类型分派与宏展开基础设施
 * @file    yypack_fields.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-21
 * **********************************************************************
 * @remarks
 * 本头是各用途族（TEXT / PRINT / STRUCT_STR / BUFFER / STREAM）共用的底层
 * 实现，对用户不直接暴露，只提供三样东西：
 *
 * 1. **字段描述符**：MemberRef（成员引用）+ PackField（字段名 + 成员引用），
 *    各族在此之上挂自己的修饰（TEXT/PRINT 的格式化、BUFFER/STREAM 的
 *    编码解码）；
 * 2. **字段遍历原语**：forEachField 统一遍历两种字段元数据格式 ——
 *    新的 PackField 格式，以及旧 YY_PACK_REFLECT 产出的
 *    std::pair<const char*, MemberPtr> 格式（老代码兼容）；
 * 3. **宏展开基础设施**：YY_PACK_FOREACH_GROUP / YY_PACK_FOREACH_ITEM，
 *    支持「分组列表 → 组成员」两级展开，每级最多 30 项。
 *
 * 展开机制说明：
 *   - 第一层遍历分组列表，每个分组整体作为一个实参传入（括号保护逗号）；
 *     分派靠 token 粘贴取分组名的首 token（O(...) → _O，C(...) → _C），
 *     因此各族的分组字母由各族自己定义，互不干扰；
 *   - 第二层遍历某个分组内的成员，展开为逗号分隔的元素序列；
 *   - 两层均为逗号分隔输出，故可直接塞进 std::make_tuple(...)；
 *   - 采用「展开宏 → 参数消费」模式，兼容 MSVC 预处理器。
 *
 * 使用示例（各族的宏内部即以此方式组织）：
 *   // 语义等价于：O 组两个普通成员 + C 组一个自定义成员
 *   YY_PACK_FOREACH_GROUP( O( id, name ), C( fmt, price ) )
 ************************************************************************/
#pragma once

#include <cstddef>
#include <cstring>
#include <functional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

namespace yy {
namespace detail {

/************************************************************************
 * @brief   成员引用：封装「某类型的某个成员指针」
 * @tparam  Owner 所属结构体类型
 * @tparam  Ptr   成员指针（非类型模板参数）
 * **********************************************************************
 * @remarks
 * 用 C++17 的非类型模板参数承载成员指针，使字段元数据可以放进 tuple，
 * 且成员类型可在编译期由 member_type 取得（供 if constexpr 分派使用）。
 ************************************************************************/
template <typename Owner, auto Ptr>
struct MemberRef
{
    using owner_type  = Owner;
    using member_type = std::remove_cv_t<
        std::remove_reference_t<decltype( std::declval<Owner&>().*Ptr )>>;
    static constexpr auto ptr = Ptr;
};

/************************************************************************
 * @brief   统一字段描述符：字段名 + 成员引用
 * @tparam  Ref 成员引用类型（MemberRef 或旧格式的 LegacyRef）
 * ************************************************************************/
template <typename Ref>
struct PackField
{
    const char* name;
    Ref ref;
};

/************************************************************************
 * @brief   旧格式成员引用：包装 YY_PACK_REFLECT 产出的裸成员指针
 * @tparam  MemberPtr 成员指针类型
 * ************************************************************************/
template <typename MemberPtr>
struct LegacyRef
{
    MemberPtr ptr;
};

/************************************************************************
 * @brief   旧格式字段适配器：std::pair 转 PackField
 * @param   f 旧格式字段（成员名 + 成员指针）
 * @return  统一格式的字段描述符
 ************************************************************************/
template <typename MemberPtr>
inline PackField<LegacyRef<MemberPtr>> adaptLegacyField(
    const std::pair<const char*, MemberPtr>& f )
{
    return PackField<LegacyRef<MemberPtr>> {
        f.first, LegacyRef<MemberPtr> { f.second }
    };
}

/************************************************************************
 * @brief   遍历单个字段（旧格式：成员名 + 成员指针）
 * @param   f  旧格式字段
 * @param   fn 访问器，签名为 fn(const char* name, MemberPtr ptr)
 ************************************************************************/
template <typename MemberPtr, typename Fn>
inline void visitField( const std::pair<const char*, MemberPtr>& f, Fn&& fn )
{
    fn( f.first, f.second );
}

/************************************************************************
 * @brief   遍历单个字段（新格式：PackField）
 * @param   f  新格式字段
 * @param   fn 访问器，签名为 fn(const char* name, MemberPtr ptr)
 ************************************************************************/
template <typename Ref, typename Fn>
inline void visitField( const PackField<Ref>& f, Fn&& fn )
{
    fn( f.name, Ref::ptr );
}

/************************************************************************
 * @brief   遍历字段元数据（兼容新旧两种格式）
 * @param   fields 字段元数据 tuple
 * @param   fn     访问器，签名为 fn(const char* name, MemberPtr ptr)
 * **********************************************************************
 * @remarks
 * 字段顺序即序列化顺序：写读两端使用同一 tuple 顺序，天然一致。
 ************************************************************************/
template <typename Fields, typename Fn>
inline void forEachField( const Fields& fields, Fn&& fn )
{
    std::apply( [ & ]( const auto&... f ) { ( visitField( f, fn ), ... ); },
                fields );
}

/************************************************************************
 * @brief   值类型分类：算术 / 字符串 / C 数组 / 容器
 * @tparam  T 成员类型
 * **********************************************************************
 * @remarks
 * 各族按此分类做 if constexpr 分派；字符串特指 const char* / char* /
 * std::string 三者。
 ************************************************************************/
template <typename T>
struct PackValueTraits
{
    static constexpr bool is_arithmetic = std::is_arithmetic<T>::value;
    static constexpr bool is_char   = std::is_same<T, char>::value
                                      || std::is_same<T, signed char>::value
                                      || std::is_same<T, unsigned char>::value;
    static constexpr bool is_string = std::is_same<T, std::string>::value
                                      || std::is_same<T, const char*>::value
                                      || std::is_same<T, char*>::value;
    static constexpr bool is_array  = std::is_array<T>::value;
    static constexpr bool is_enum   = std::is_enum<T>::value;
};

//=============================================================================
// 各用途族的元数据容器与类型级标记（主模板声明）
// 各族在自己的头文件里生成特化，容器互相独立，修饰语义互不外溢
//=============================================================================

/************************************************************************
 * @brief   TEXT 族字段元数据容器（主模板为空，由 YY_PACK_TEXT 生成特化）
 * @tparam  T 目标结构体类型
 ************************************************************************/
template <typename T>
struct TextFields
{
};

/************************************************************************
 * @brief   PRINT 族字段元数据容器（主模板为空，由 YY_PACK_PRINT 生成特化）
 * @tparam  T 目标结构体类型
 ************************************************************************/
template <typename T>
struct PrintFields
{
};

/************************************************************************
 * @brief   是否已声明 TEXT 族
 * @tparam  T 待检查的类型
 ************************************************************************/
template <typename T>
struct is_yypack_text : std::false_type
{
};

/************************************************************************
 * @brief   是否已声明 PRINT 族
 * @tparam  T 待检查的类型
 ************************************************************************/
template <typename T>
struct is_yypack_print : std::false_type
{
};

/************************************************************************
 * @brief   二进制字段自定义编码函数类型（BUFFER / STREAM 两族共用）
 * **********************************************************************
 * @remarks
 * 类型擦除：stream 指向底层数据流（yy::DataStream），owner 指向宿主对象，
 * name 为字段名；由宏生成的 lambda 负责还原成具体类型后调用用户函数。
 ************************************************************************/
using PackEncodeFn = std::function<bool( void*, const void*, const char* )>;

/************************************************************************
 * @brief   二进制字段自定义解码函数类型（BUFFER / STREAM 两族共用）
 ************************************************************************/
using PackDecodeFn = std::function<bool( void*, void*, const char* )>;

/************************************************************************
 * @brief   二进制族字段描述符（BUFFER / STREAM 两族共用元素类型）
 * @tparam  Ref 成员引用类型
 * ************************************************************************
 * @remarks
 * 两族的**元数据容器**互相独立（BufferFields<T> / StreamFields<T>），
 * 字段元素类型共用，编解码实现因此可以复用；元数据不共享，修饰不外溢。
 ************************************************************************/
template <typename Ref>
struct PackBinaryField
{
    using ref_type = Ref;
    const char* name;
    Ref ref;
    PackEncodeFn enc;
    PackDecodeFn dec;
};

/************************************************************************
 * @brief   BUFFER 族字段元数据容器（主模板为空，由 YY_PACK_BUFFER 生成特化）
 * @tparam  T 目标结构体类型
 ************************************************************************/
template <typename T>
struct BufferFields
{
};

/************************************************************************
 * @brief   STREAM 族字段元数据容器（主模板为空，由 YY_PACK_STREAM 生成特化）
 * @tparam  T 目标结构体类型
 ************************************************************************/
template <typename T>
struct StreamFields
{
};

/************************************************************************
 * @brief   是否已声明 BUFFER 族
 * @tparam  T 待检查的类型
 ************************************************************************/
template <typename T>
struct is_yypack_buffer : std::false_type
{
};

/************************************************************************
 * @brief   是否已声明 STREAM 族
 * @tparam  T 待检查的类型
 ************************************************************************/
template <typename T>
struct is_yypack_stream : std::false_type
{
};

//=============================================================================
// 容器扩展点：供第三方容器（如 Qt 的 QList / QString）接入序列化
// 通过 YY_PACK_AS_SEQUENCE / AS_ASSOC / AS_TEXT / AS_BYTES 宏声明
//=============================================================================

/************************************************************************
 * @brief   可扩展容器类别：序列容器（长度前缀 + 逐元素）
 * @tparam  T 容器类型
 * **********************************************************************
 * @remarks
 * 默认为 false；用 YY_PACK_AS_SEQUENCE( QList ) 之类的宏声明后为 true。
 * 序列容器要求提供 size() 与 begin()/end()。
 ************************************************************************/
template <typename T>
struct IsPackSequence : std::false_type
{
};

/************************************************************************
 * @brief   可扩展容器类别：关联容器（长度前缀 + 逐 kv 对）
 * @tparam  T 容器类型
 * **********************************************************************
 * @remarks
 * 元素需提供 .first / .second（如 std::pair 与 Qt 的 QPair）。
 ************************************************************************/
template <typename T>
struct IsPackAssoc : std::false_type
{
};

/************************************************************************
 * @brief   可扩展容器类别：文本容器
 * @tparam  T 容器类型
 ************************************************************************/
template <typename T>
struct IsPackText : std::false_type
{
};

/************************************************************************
 * @brief   可扩展容器类别：字节容器
 * @tparam  T 容器类型
 ************************************************************************/
template <typename T>
struct IsPackBytes : std::false_type
{
};

/************************************************************************
 * @brief   文本 / 字节容器的字节转换器
 * @tparam  T 容器类型
 * **********************************************************************
 * @remarks
 * 默认实现适用于「内容本身就是字节序列」的类型（如 std::string）；
 * 第三方类型（如 Qt 的 QString）用 YY_PACK_AS_TEXT 宏指定转换表达式。
 ************************************************************************/
template <typename T>
struct PackTextCodec
{
    static std::string toBytes( const T& value ) { return value; }

    static void fromBytes( const std::string& bytes, T& value )
    {
        value = bytes;
    }
};

/************************************************************************
 * @brief   字节容器的字节转换器
 * @tparam  T 容器类型
 ************************************************************************/
template <typename T>
struct PackBytesCodec
{
    static std::string toBytes( const T& value )
    {
        return std::string( value.data(), value.size() );
    }

    static void fromBytes( const std::string& bytes, T& value )
    {
        value.resize( bytes.size() );
        if ( !bytes.empty() )
        {
            std::memcpy( value.data(), bytes.data(), bytes.size() );
        }
    }
};

}  // namespace detail
}  // namespace yy

//=============================================================================
// 容器扩展宏：把第三方容器（如 Qt 的 QList / QString）接入序列化
// 本组宏不引入任何第三方头文件，只生成 trait 特化
//=============================================================================

/************************************************************************
 * @brief   把类容器类型接入「序列容器」序列化路径
 * @param   TYPE 容器类型名（模板类，元素类型为第一个模板参数）
 * **********************************************************************
 * @remarks
 * 序列化格式：uint32 元素个数 + 逐元素（与 std::vector 一致）。
 * 容器需提供 size() 与 begin()/end()，元素需可被序列化。
 *
 * 典型用法（Qt）：
 *   #include <QList>
 *   YY_PACK_AS_SEQUENCE( QList );      // QList<T> / QVector<T> 等
 *   YY_PACK_AS_SEQUENCE( QSet );
 *
 * 注意：宏在**全局命名空间**调用；TYPE 必须已被声明（模板参数个数不限）。
 *
 * 模板参数个数说明：偏特化写作 TYPE<A...>（纯包展开），因此单参数
 * （QList<T>）、双参数（QMap<K, V>）及带分配器的多参数类型都能匹配；
 * 形如 TYPE<T, A...> 的写法在 clang 下会被判为「模板实参过多」而拒绝。
 ************************************************************************/
#define YY_PACK_AS_SEQUENCE( TYPE )                                \
    template <typename... A>                                       \
    struct yy::detail::IsPackSequence<TYPE<A...>> : std::true_type \
    {                                                              \
    };

/************************************************************************
 * @brief   把类容器类型接入「关联容器」序列化路径
 * @param   TYPE 容器类型名（模板类，键类型为第一个模板参数）
 * **********************************************************************
 * @remarks
 * 序列化格式：uint32 元素个数 + 逐对（先键后值），与 std::map 一致。
 * 元素需提供 .first / .second。
 *
 * 典型用法（Qt）：
 *   #include <QMap>
 *   YY_PACK_AS_ASSOC( QMap );
 ************************************************************************/
#define YY_PACK_AS_ASSOC( TYPE )                                \
    template <typename... A>                                    \
    struct yy::detail::IsPackAssoc<TYPE<A...>> : std::true_type \
    {                                                           \
    };

/************************************************************************
 * @brief   把类类型接入「文本容器」序列化路径
 * @param   TYPE     类型名（非模板类）
 * @param   TO_EXPR  转字节表达式（形参 v 为 const TYPE&，返回可转 std::string）
 * @param   FROM_EXPR 由字节还原表达式（形参 s 为 const std::string&，v 为
 * TYPE&）
 * **********************************************************************
 * @remarks
 * 序列化格式：uint32 字节长度 + 字节内容，与 std::string 一致。
 *
 * 典型用法（Qt）：
 *   #include <QString>
 *   YY_PACK_AS_TEXT( QString,
 *                    v.toUtf8().toStdString(),
 *                    v = QString::fromUtf8( s.c_str() ) );
 ************************************************************************/
#define YY_PACK_AS_TEXT( TYPE, TO_EXPR, FROM_EXPR )                           \
    template <>                                                               \
    struct yy::detail::IsPackText<TYPE> : std::true_type                      \
    {                                                                         \
    };                                                                        \
    template <>                                                               \
    struct yy::detail::PackTextCodec<TYPE>                                    \
    {                                                                         \
        static std::string toBytes( const TYPE& v ) { return TO_EXPR; }       \
        static void fromBytes( const std::string& s, TYPE& v ) { FROM_EXPR; } \
    };

/************************************************************************
 * @brief   把类类型接入「字节容器」序列化路径
 * @param   TYPE     类型名（非模板类）
 * @param   TO_EXPR  转字节表达式（形参 v 为 const TYPE&，返回可转 std::string）
 * @param   FROM_EXPR 由字节还原表达式（形参 s 为 const std::string&，v 为
 * TYPE&）
 * **********************************************************************
 * @remarks
 * 序列化格式：uint32 字节长度 + 原始字节。
 * 默认转换器要求类型提供 data() / size() / resize()。
 *
 * 典型用法（Qt）：
 *   #include <QByteArray>
 *   YY_PACK_AS_BYTES( QByteArray,
 *                     std::string( v.constData(), v.size() ),
 *                     v = QByteArray( s.data(), static_cast<int>( s.size() ) )
 * );
 ************************************************************************/
#define YY_PACK_AS_BYTES( TYPE, TO_EXPR, FROM_EXPR )                          \
    template <>                                                               \
    struct yy::detail::IsPackBytes<TYPE> : std::true_type                     \
    {                                                                         \
    };                                                                        \
    template <>                                                               \
    struct yy::detail::PackBytesCodec<TYPE>                                   \
    {                                                                         \
        static std::string toBytes( const TYPE& v ) { return TO_EXPR; }       \
        static void fromBytes( const std::string& s, TYPE& v ) { FROM_EXPR; } \
    };

//=============================================================================
// 宏展开基础设施：两级展开（分组列表 → 组成员），每级最多 30 项
// GCC / Clang 与 MSVC 采用各自的展开形式（MSVC 需先消费再展开）
//=============================================================================

// ---- 强制展开包装：MSVC 预处理器把 __VA_ARGS__ 当作普通参数、最后才展开，
// gcc / clang 则先展开；MSVC 分支统一用本包装「先消费再展开」 ----
#define YY_PACK_F_EXPAND( x ) x

// ---- 参数计数：取实参个数 N，拼出对应的 LEVEL##N ----
#define YY_PACK_F_COUNT( LEVEL,  \
                         ACTION, \
                         _30,    \
                         _29,    \
                         _28,    \
                         _27,    \
                         _26,    \
                         _25,    \
                         _24,    \
                         _23,    \
                         _22,    \
                         _21,    \
                         _20,    \
                         _19,    \
                         _18,    \
                         _17,    \
                         _16,    \
                         _15,    \
                         _14,    \
                         _13,    \
                         _12,    \
                         _11,    \
                         _10,    \
                         _9,     \
                         _8,     \
                         _7,     \
                         _6,     \
                         _5,     \
                         _4,     \
                         _3,     \
                         _2,     \
                         _1,     \
                         N,      \
                         ... )   \
    LEVEL##N

#if !defined( _MSC_VER ) || defined( __clang__ )

// ================= GCC / Clang：显式传参 =================
// ---- 第一层：遍历「分组列表」，每个分组整体作为一个实参（逗号分隔输出） ----
#define YY_PACK_F2_1( DISPATCH, M ) DISPATCH( M )
#define YY_PACK_F2_2( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_1( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_3( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_2( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_4( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_3( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_5( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_4( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_6( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_5( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_7( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_6( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_8( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_7( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_9( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_8( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_10( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_9( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_11( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_10( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_12( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_11( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_13( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_12( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_14( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_13( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_15( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_14( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_16( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_15( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_17( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_16( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_18( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_17( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_19( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_18( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_20( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_19( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_21( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_20( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_22( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_21( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_23( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_22( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_24( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_23( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_25( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_24( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_26( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_25( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_27( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_26( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_28( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_27( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_29( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_28( DISPATCH, __VA_ARGS__ )
#define YY_PACK_F2_30( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_29( DISPATCH, __VA_ARGS__ )

// ---- 第二层：遍历「组成员列表」（逗号分隔输出） ----
#define YY_PACK_F1_1( ITEM, M ) ITEM( M )
#define YY_PACK_F1_2( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_1( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_3( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_2( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_4( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_3( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_5( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_4( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_6( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_5( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_7( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_6( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_8( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_7( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_9( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_8( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_10( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_9( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_11( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_10( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_12( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_11( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_13( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_12( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_14( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_13( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_15( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_14( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_16( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_15( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_17( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_16( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_18( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_17( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_19( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_18( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_20( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_19( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_21( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_20( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_22( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_21( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_23( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_22( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_24( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_23( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_25( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_24( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_26( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_25( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_27( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_26( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_28( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_27( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_29( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_28( ITEM, __VA_ARGS__ )
#define YY_PACK_F1_30( ITEM, M, ... ) \
    YY_PACK_F1_1( ITEM, M ), YY_PACK_F1_29( ITEM, __VA_ARGS__ )

// ---- 展开入口 ----
#define YY_PACK_FOREACH_GROUP( DISPATCH, ... ) \
    YY_PACK_F_COUNT( YY_PACK_F2,               \
                     DISPATCH,                 \
                     __VA_ARGS__,              \
                     _30,                      \
                     _29,                      \
                     _28,                      \
                     _27,                      \
                     _26,                      \
                     _25,                      \
                     _24,                      \
                     _23,                      \
                     _22,                      \
                     _21,                      \
                     _20,                      \
                     _19,                      \
                     _18,                      \
                     _17,                      \
                     _16,                      \
                     _15,                      \
                     _14,                      \
                     _13,                      \
                     _12,                      \
                     _11,                      \
                     _10,                      \
                     _9,                       \
                     _8,                       \
                     _7,                       \
                     _6,                       \
                     _5,                       \
                     _4,                       \
                     _3,                       \
                     _2,                       \
                     _1 )( DISPATCH, __VA_ARGS__ )
#define YY_PACK_FOREACH_ITEM( ITEM, ... ) \
    YY_PACK_F_COUNT( YY_PACK_F1,          \
                     ITEM,                \
                     __VA_ARGS__,         \
                     _30,                 \
                     _29,                 \
                     _28,                 \
                     _27,                 \
                     _26,                 \
                     _25,                 \
                     _24,                 \
                     _23,                 \
                     _22,                 \
                     _21,                 \
                     _20,                 \
                     _19,                 \
                     _18,                 \
                     _17,                 \
                     _16,                 \
                     _15,                 \
                     _14,                 \
                     _13,                 \
                     _12,                 \
                     _11,                 \
                     _10,                 \
                     _9,                  \
                     _8,                  \
                     _7,                  \
                     _6,                  \
                     _5,                  \
                     _4,                  \
                     _3,                  \
                     _2,                  \
                     _1 )( ITEM, __VA_ARGS__ )

#else  // MSVC

// ================= MSVC：先消费再展开 =================
// 参见
// https://stackoverflow.com/questions/5134523/msvc-doesnt-expand-va-args-correctly
// MSVC 预处理器把 __VA_ARGS__ 当作普通参数、最后才展开，gcc 则先展开，
// 故此处需先消费再展开（宏名后跟括号，展开后自然形成参数列表）
// ---- 第一层：遍历「分组列表」，每个分组整体作为一个实参（逗号分隔输出） ----
#define YY_PACK_F2_1( DISPATCH, M ) DISPATCH( M )
#define YY_PACK_F2_2( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_1 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_3( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_2 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_4( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_3 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_5( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_4 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_6( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_5 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_7( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_6 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_8( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_7 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_9( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_8 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_10( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_9 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_11( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_10 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_12( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_11 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_13( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_12 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_14( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_13 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_15( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_14 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_16( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_15 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_17( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_16 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_18( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_17 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_19( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_18 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_20( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_19 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_21( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_20 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_22( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_21 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_23( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_22 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_24( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_23 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_25( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_24 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_26( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_25 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_27( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_26 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_28( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_27 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_29( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_28 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_F2_30( DISPATCH, M, ... ) \
    DISPATCH( M ), YY_PACK_F2_29 YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )

// ---- 第二层：遍历「组成员列表」（逗号分隔输出） ----
#define YY_PACK_F1_1( ITEM, M ) ITEM( M )
#define YY_PACK_F1_2( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_3( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_4( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_5( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_6( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_7( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_8( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_9( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_10( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_11( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_12( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_13( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_14( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_15( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_16( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_17( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_18( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_19( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_20( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_21( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_22( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_23( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_24( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_25( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_26( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_27( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_28( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_29( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )
#define YY_PACK_F1_30( ITEM, M, ... ) \
    YY_PACK_F1_1 YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )

// ---- 展开入口 ----
#define YY_PACK_FOREACH_GROUP( DISPATCH, ... )      \
    YY_PACK_F_EXPAND( YY_PACK_F_COUNT( YY_PACK_F2,  \
                                       DISPATCH,    \
                                       __VA_ARGS__, \
                                       _30,         \
                                       _29,         \
                                       _28,         \
                                       _27,         \
                                       _26,         \
                                       _25,         \
                                       _24,         \
                                       _23,         \
                                       _22,         \
                                       _21,         \
                                       _20,         \
                                       _19,         \
                                       _18,         \
                                       _17,         \
                                       _16,         \
                                       _15,         \
                                       _14,         \
                                       _13,         \
                                       _12,         \
                                       _11,         \
                                       _10,         \
                                       _9,          \
                                       _8,          \
                                       _7,          \
                                       _6,          \
                                       _5,          \
                                       _4,          \
                                       _3,          \
                                       _2,          \
                                       _1 ) )       \
    YY_PACK_F_EXPAND( ( DISPATCH, __VA_ARGS__ ) )
#define YY_PACK_FOREACH_ITEM( ITEM, ... )           \
    YY_PACK_F_EXPAND( YY_PACK_F_COUNT( YY_PACK_F1,  \
                                       ITEM,        \
                                       __VA_ARGS__, \
                                       _30,         \
                                       _29,         \
                                       _28,         \
                                       _27,         \
                                       _26,         \
                                       _25,         \
                                       _24,         \
                                       _23,         \
                                       _22,         \
                                       _21,         \
                                       _20,         \
                                       _19,         \
                                       _18,         \
                                       _17,         \
                                       _16,         \
                                       _15,         \
                                       _14,         \
                                       _13,         \
                                       _12,         \
                                       _11,         \
                                       _10,         \
                                       _9,          \
                                       _8,          \
                                       _7,          \
                                       _6,          \
                                       _5,          \
                                       _4,          \
                                       _3,          \
                                       _2,          \
                                       _1 ) )       \
    YY_PACK_F_EXPAND( ( ITEM, __VA_ARGS__ ) )

#endif
