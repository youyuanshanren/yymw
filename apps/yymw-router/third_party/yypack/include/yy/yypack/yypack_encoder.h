/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 通用编码器模板：YYEncoder<Writer>
 * @file    yypack_encoder.h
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
 * - 模板参数由 xpack 的 XEncoder 改为 YYEncoder<Writer>，Writer 需提供
 *   Name / support_null / encode_xxx / ArrayBegin / ArrayEnd /
 *   ObjectBegin / ObjectEnd / WriteNull / IndexKey / String 接口；
 * - 支持类型与 YYDecoder 对称：算术类型、枚举、bool、字符串、C 数组、
 *   vector / list / deque / set / unordered_set / map / unordered_map、
 *   pair、tuple、optional、variant，以及嵌套的 YY_PACK_JSON 声明结构体；
 * - 编码结果由 Writer 落地（JSON 后端见 yypack_json_encoder.h）；
 * - 命名空间由 xpack 改为 yypack，宏前缀同步改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_ENCODER_H
#define YY_YYPACK_ENCODER_H

#include <cstddef>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "yypack_config.h"
#include "yypack_extend.h"
#include "yypack_numeric.h"
#include "yypack_traits.h"

namespace yypack {

/************************************************************************
 * @brief   通用编码器模板
 * @tparam  Writer 后端写实现（需提供 Name/support_null/encode_xxx/
 *          ArrayBegin/ArrayEnd/ObjectBegin/ObjectEnd/WriteNull/IndexKey/
 *          String 接口）
 ************************************************************************/
template <typename Writer>
class YYEncoder : private yy_noncopyable
{
    typedef YYEncoder<Writer> encoder;
    Writer& _w;

public:
    explicit YYEncoder( Writer& w )
        : _w( w )
    {
    }

    const char* Name() const { return Writer::Name(); }

    // 调用 String 后编码器结束工作，不应再使用
    inline std::string String() { return _w.String(); }

#define YYPACK_WRITE_EMPTY( cond )                                   \
    if ( cond )                                                      \
    {                                                                \
        if ( Extend::OmitEmpty( ext ) )                              \
        {                                                            \
            return false;                                            \
        }                                                            \
        else if ( Writer::support_null && Extend::EmptyNull( ext ) ) \
        {                                                            \
            return _w.WriteNull( key, ext );                         \
        }                                                            \
    }

    // 基础类型
    bool encode( const char* key, const bool& val, const Extend* ext )
    {
        YYPACK_WRITE_EMPTY( !val );
        return _w.encode_bool( key, val, ext );
    }

    bool encode( const char* key, const std::string& val, const Extend* ext )
    {
        YYPACK_WRITE_EMPTY( val.empty() );
        return _w.encode_string( key, val, ext );
    }

    template <class T>
    typename yy_enable_if<numeric<T>::value, bool>::type
    encode( const char* key, const T& val, const Extend* ext )
    {
        YYPACK_WRITE_EMPTY( val == 0 );
        return _w.encode_number( key, val, ext );
    }

    // C 数组
    template <class T, size_t N>
    inline bool encode( const char* key,
                        const T ( &val )[ N ],
                        const Extend* ext )
    {
        return this->encode( key, val, N, ext );
    }

    template <class T>
    bool encode( const char* key, const T* val, size_t N, const Extend* ext )
    {
        YYPACK_WRITE_EMPTY( ( N == 0 ) );

        _w.ArrayBegin( key, ext );
        for ( size_t i = 0; i < N; ++i )
        {
            this->encode( _w.IndexKey( i ), val[ i ], nullptr );
        }
        _w.ArrayEnd( key, ext );
        return true;
    }

    inline bool encode( const char* key,
                        const char* val,
                        size_t N,
                        const Extend* ext )
    {
        (void)N;
        std::string str( val );
        return this->encode( key, str, ext );
    }

    // vector / list / deque / set / unordered_set 序列与集合
    template <class T>
    inline bool encode( const char* key,
                        const std::vector<T>& val,
                        const Extend* ext )
    {
        return encode_list<std::vector<T>>( key, val, ext );
    }

    template <class T>
    inline bool encode( const char* key,
                        const std::list<T>& val,
                        const Extend* ext )
    {
        return encode_list<std::list<T>>( key, val, ext );
    }

    template <class T>
    inline bool encode( const char* key,
                        const std::deque<T>& val,
                        const Extend* ext )
    {
        return encode_list<std::deque<T>>( key, val, ext );
    }

    template <class T>
    inline bool encode( const char* key,
                        const std::set<T>& val,
                        const Extend* ext )
    {
        return encode_list<std::set<T>>( key, val, ext );
    }

    template <class T>
    inline bool encode( const char* key,
                        const std::unordered_set<T>& val,
                        const Extend* ext )
    {
        return encode_list<std::unordered_set<T>>( key, val, ext );
    }

    // map / unordered_map 映射
    template <class K, class V>
    inline bool encode( const char* key,
                        const std::map<K, V>& val,
                        const Extend* ext )
    {
        return encode_map<const std::map<K, V>>( key, val, ext );
    }

    template <class K, class V>
    inline bool encode( const char* key,
                        const std::unordered_map<K, V>& val,
                        const Extend* ext )
    {
        return encode_map<const std::unordered_map<K, V>>( key, val, ext );
    }

    // YY_PACK_JSON 声明的结构体（排除 TOML 后端下的同类型 TOML 声明）
    template <class T>
    inline typename yy_enable_if<
        is_yypack_out<T>::value && !is_yypack_xtype<T>::value
            && !( is_yypack_toml_out<T>::value
                  && is_yypack_toml_coder<Writer>::value ),
        bool>::type
    encode( const char* key, const T& val, const Extend* ext )
    {
        return encode_struct( key, val, ext );
    }

    // YY_PACK_TOML 声明的结构体（TOML 族独立路径，与 JSON 族并列）
    template <class T>
    inline typename yy_enable_if<
        is_yypack_toml_out<T>::value && !is_yypack_xtype<T>::value
            && !( is_yypack_out<T>::value
                  && !is_yypack_toml_coder<Writer>::value ),
        bool>::type
    encode( const char* key, const T& val, const Extend* ext )
    {
        return encode_struct_toml( key, val, ext );
    }

    // 类型级自定义（is_yypack_xtype）
    template <class T>
    inline YYPACK_IS_XTYPE( Writer, T )
        encode( const char* key, const T& val, const Extend* ext )
    {
        return encode_xtype( key, val, ext );
    }

    // shared_ptr 智能指针
    template <class T>
    bool encode( const char* key,
                 const std::shared_ptr<T>& val,
                 const Extend* ext )
    {
        if ( val.get() == nullptr )
        {
            return _w.WriteNull( key, ext );
        }
        return this->encode( key, *val, ext );
    }

    // enum（走底层整型）
    template <class T>
    typename yy_enable_if<std::is_enum<T>::value && !is_yypack_xtype<T>::value,
                          bool>::type
    encode( const char* key, const T& val, const Extend* ext )
    {
        typename std::underlying_type<T>::type tmp =
            static_cast<typename std::underlying_type<T>::type>( val );
        return this->encode( key, tmp, ext );
    }

    // 裸指针不支持
    template <class T>
    typename yy_enable_if<std::is_pointer<T>::value, bool>::type
    encode( const char* key, const T& val, const Extend* ext )
    {
        static_assert( !std::is_pointer<T>::value,
                       "yypack: no support pointer, use shared_ptr please" );
        (void)key;
        (void)val;
        (void)ext;
        return false;
    }

    template <class T>
    inline bool encode_xtype( const char* key, const T& val, const Extend* ext )
    {
        return yypack_xtype_encode( *this, key, val, ext );
    }

    // type_spec 扩展点
    template <typename T>
    inline
        typename yy_enable_if<is_yypack_type_spec<Writer, T>::value, bool>::type
        encode( const char* key, const T& val, const Extend* ext )
    {
        return _w.encode_type_spec( key, val, ext );
    }

    // 仅用于 YY_PACK_JSON 声明的结构体
    template <class T>
    typename yy_enable_if<is_yypack_out<T>::value && !is_yypack_xtype<T>::value,
                          bool>::type
    encode_struct( const char* key, const T& val, const Extend* ext )
    {
        bool inherit =
            0 != ( YY_PACK_CTRL_FLAG_INHERIT & Extend::CtrlFlag( ext ) );
        if ( !inherit )
        {
            _w.ObjectBegin( key, ext );
        }
        bool ret = __yy_pack_encode_out( *this, val, ext );
        if ( !inherit )
        {
            _w.ObjectEnd( key, ext );
        }
        return ret;
    }

    // 仅用于 YY_PACK_TOML 声明的结构体（TOML 族独立路径，与 JSON 族并列）
    template <class T>
    typename yy_enable_if<is_yypack_toml_out<T>::value
                              && !is_yypack_xtype<T>::value,
                          bool>::type
    encode_struct_toml( const char* key, const T& val, const Extend* ext )
    {
        bool inherit =
            0 != ( YY_PACK_CTRL_FLAG_INHERIT & Extend::CtrlFlag( ext ) );
        if ( !inherit )
        {
            _w.ObjectBegin( key, ext );
        }
        bool ret = __yy_pack_toml_encode_out( *this, val, ext );
        if ( !inherit )
        {
            _w.ObjectEnd( key, ext );
        }
        return ret;
    }

    // 手工编码辅助
    inline void ArrayBegin( const char* key, const Extend* ext )
    {
        _w.ArrayBegin( key, ext );
    }

    inline void ArrayEnd( const char* key, const Extend* ext )
    {
        _w.ArrayEnd( key, ext );
    }

    inline void ObjectBegin( const char* key, const Extend* ext )
    {
        _w.ObjectBegin( key, ext );
    }

    inline void ObjectEnd( const char* key, const Extend* ext )
    {
        _w.ObjectEnd( key, ext );
    }

    inline void WriteNull( const char* key, const Extend* ext )
    {
        _w.WriteNull( key, ext );
    }

    template <class T>
    encoder& add( const char* key, const T& val, const Extend* ext = nullptr )
    {
        this->encode( key, val, ext );
        return *this;
    }

    encoder& ob( const char* key )
    {
        this->ObjectBegin( key, nullptr );
        return *this;
    }

    encoder& oe( const char* key = nullptr )
    {
        this->ObjectEnd( key, nullptr );
        return *this;
    }

    encoder& ab( const char* key )
    {
        this->ArrayBegin( key, nullptr );
        return *this;
    }

    encoder& ae( const char* key = nullptr )
    {
        this->ArrayEnd( key, nullptr );
        return *this;
    }

private:
    template <class LIST>
    bool encode_list( const char* key, const LIST& val, const Extend* ext )
    {
        size_t s = val.size();
        YYPACK_WRITE_EMPTY( ( s == 0 ) );

        _w.ArrayBegin( key, ext );
        size_t i = 0;
        for ( typename LIST::const_iterator it = val.begin(); it != val.end();
              ++it, ++i )
        {
            this->encode( _w.IndexKey( i ), *it, nullptr );
        }
        _w.ArrayEnd( key, ext );
        return true;
    }

    template <class Map>
    bool encode_map( const char* key, const Map& val, const Extend* ext )
    {
        size_t s = val.size();
        YYPACK_WRITE_EMPTY( ( s == 0 ) );

        _w.ObjectBegin( key, ext );
        for ( typename Map::const_iterator it = val.begin(); it != val.end();
              ++it )
        {
            std::string mapKey = keyConvert( it->first );
            this->encode( mapKey.c_str(), it->second, nullptr );
        }
        _w.ObjectEnd( key, ext );
        return true;
    }

    inline std::string keyConvert( const std::string& key ) { return key; }

    template <class T>
    typename yy_enable_if<std::is_enum<T>::value, std::string>::type keyConvert(
        const T& key )
    {
        typename std::underlying_type<T>::type tmp =
            static_cast<typename std::underlying_type<T>::type>( key );
        return Util::itoa( tmp );
    }

    template <class T>
    inline typename yy_enable_if<numeric<T>::is_integer, std::string>::type
    keyConvert( const T& key )
    {
        return Util::itoa( key );
    }

#undef YYPACK_WRITE_EMPTY
};

}  // namespace yypack

#endif  // YY_YYPACK_ENCODER_H
