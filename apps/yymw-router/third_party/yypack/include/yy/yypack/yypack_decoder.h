/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 通用解码器模板：YYDecoder<Node>
 * @file    yypack_decoder.h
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
 * - 模板参数由 xpack 的 XDecoder 改为 YYDecoder<Node>，Node 需提供
 *   Name / operator bool / IsNull / Find / At / Size / Next / Get 接口；
 * - 支持类型：算术类型、枚举、bool、字符串、C 数组、vector / list / deque /
 *   set / unordered_set / map / unordered_map、pair、tuple、
 *   optional、variant，以及嵌套的 YY_PACK_JSON 声明结构体；
 * - 必填字段（M FLAG）缺失时抛异常；optional 字段缺失返回无效节点；
 * - 命名空间由 xpack 改为 yypack，宏前缀同步改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_DECODER_H
#define YY_YYPACK_DECODER_H

#include <cstddef>
#include <cstring>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "yypack_config.h"
#include "yypack_extend.h"
#include "yypack_numeric.h"
#include "yypack_traits.h"
#include "yypack_util.h"

namespace yypack {

/************************************************************************
 * @brief   通用解码器模板
 * @tparam  Node 后端节点实现（需提供 Name/operator bool/IsNull/Find/At/
 *          Size/Next/Get 接口）
 ************************************************************************/
template <class Node>
class YYDecoder
{
public:
    typedef YYDecoder<Node> decoder;

    YYDecoder( const decoder* parent, const char* key, Node node )
        : _p( parent )
        , _k( key )
        , _i( -1 )
        , _n( node )
    {
    }

    YYDecoder( const decoder* parent, int index, Node node )
        : _p( parent )
        , _k( nullptr )
        , _i( index )
        , _n( node )
    {
    }

    YYDecoder()
        : _p( nullptr )
        , _k( nullptr )
        , _i( -2 )
        , _n()
    {
    }

    const char* Name() const { return Node::Name(); }

    void decode_exception( const char* what, const char* key ) const
    {
        std::string err;
        err.reserve( 128 );
        if ( nullptr != what )
        {
            err.append( what );
        }
        err.append( ". (path:" );

        std::string p = path();
        err.append( p );
        if ( nullptr != key )
        {
            if ( !p.empty() )
            {
                err.append( "." );
            }
            err.append( key );
        }

        err.append( ")" );
        throw std::runtime_error( err );
    }

    // 按 key 查找子节点；mandatory 缺失抛异常
    decoder Find( const char* key, const Extend* ext )
    {
        Node child = _n.Find( *this, key, ext );
        if ( child )
        {
            return YYDecoder( this, key, child );
        }
        else if ( Extend::Mandatory( ext ) )
        {
            decode_exception( "mandatory key not found", key );
        }
        return YYDecoder();
    }

    operator bool() const { return _i != -2; }

public:
    template <class T>
    bool decode( const char* key, T& val, const Extend* ext )
    {
        decoder child = Find( key, ext );
        if ( child )
        {
            return child.decode_type( val, ext );
        }
        return false;
    }

    template <class T>
    bool decode( T& val, const Extend* ext )
    {
        return this->decode_type( val, ext );
    }

    // YY_PACK_JSON 声明的结构体
    template <class T>
    inline YYPACK_IS_XOUT( T ) decode_struct( T& val, const Extend* ext )
    {
        return __yy_pack_decode_out( *this, val, ext );
    }

    // YY_PACK_TOML 声明的结构体（TOML 族独立路径，与 JSON 族并列）
    template <class T>
    inline YYPACK_IS_TOML_XOUT( T )
        decode_struct_toml( T& val, const Extend* ext )
    {
        return __yy_pack_toml_decode_out( *this, val, ext );
    }

    template <class T>
    inline bool decode_struct( const char* key, T& val, const Extend* ext )
    {
        decoder child = Find( key, ext );
        if ( child )
        {
            return child.decode_struct( val, ext );
        }
        return false;
    }

private:
    // 数值类型
    template <class T>
    inline typename yy_enable_if<numeric<T>::value, bool>::type decode_type(
        T& val,
        const Extend* ext )
    {
        return _n.Get( *this, val, ext );
    }

    inline bool decode_type( std::string& val, const Extend* ext )
    {
        return _n.Get( *this, val, ext );
    }

    inline bool decode_type( bool& val, const Extend* ext )
    {
        return _n.Get( *this, val, ext );
    }

    // C 数组
    template <class T, size_t N>
    inline bool decode_type( T ( &val )[ N ], const Extend* ext )
    {
        return this->decode_array( val, N, ext );
    }

    // vector 序列
    template <class T>
    inline bool decode_type( std::vector<T>& val, const Extend* ext )
    {
        return this->decode_vector( val, ext );
    }

    // list 序列
    template <class T>
    inline bool decode_type( std::list<T>& val, const Extend* ext )
    {
        return this->decode_list<std::list<T>, T>( val, ext );
    }

    // deque 序列
    template <class T>
    inline bool decode_type( std::deque<T>& val, const Extend* ext )
    {
        return this->decode_list<std::deque<T>, T>( val, ext );
    }

    // set 集合
    template <class T>
    inline bool decode_type( std::set<T>& val, const Extend* ext )
    {
        return this->decode_list<std::set<T>, T>( val, ext );
    }

    // unordered_set 集合
    template <class T>
    inline bool decode_type( std::unordered_set<T>& val, const Extend* ext )
    {
        return this->decode_list<std::unordered_set<T>, T>( val, ext );
    }

    // map 映射
    template <class K, class V>
    inline bool decode_type( std::map<K, V>& val, const Extend* ext )
    {
        return decode_map<std::map<K, V>, K, V>( val, ext );
    }

    // unordered_map 映射
    template <class K, class V>
    inline bool decode_type( std::unordered_map<K, V>& val, const Extend* ext )
    {
        return decode_map<std::unordered_map<K, V>, K, V>( val, ext );
    }

    // YY_PACK_JSON 声明的结构体（排除 xtype，保证 xtype 优先）
    template <class T>
    inline
        typename yy_enable_if<is_yypack_out<T>::value
                                  && !is_yypack_xtype<T>::value
                                  && !( is_yypack_toml_out<T>::value
                                        && is_yypack_toml_coder<Node>::value ),
                              bool>::type
        decode_type( T& val, const Extend* ext )
    {
        return decode_struct( val, ext );
    }

    // YY_PACK_TOML 声明的结构体（TOML 族独立路径，与 JSON 族并列）
    template <class T>
    inline
        typename yy_enable_if<is_yypack_toml_out<T>::value
                                  && !is_yypack_xtype<T>::value
                                  && !( is_yypack_out<T>::value
                                        && !is_yypack_toml_coder<Node>::value ),
                              bool>::type
        decode_type( T& val, const Extend* ext )
    {
        return decode_struct_toml( val, ext );
    }

    // 类型级自定义（is_yypack_xtype）
    template <class T>
    inline YYPACK_IS_XTYPE( Node, T ) decode_type( T& val, const Extend* ext )
    {
        return yypack_xtype_decode( *this, val, ext );
    }

    // shared_ptr 智能指针
    template <class T>
    bool decode_type( std::shared_ptr<T>& val, const Extend* ext )
    {
        bool ret = false;
        if ( !_n.IsNull() )
        {
            val.reset( new T );
            ret = this->decode_type( *val, ext );
            if ( !ret )
            {
                val.reset();
            }
        }
        return ret;
    }

    // enum 枚举
    template <class T>
    inline typename yy_enable_if<std::is_enum<T>::value
                                     && !is_yypack_xtype<T>::value,
                                 bool>::type
    decode_type( T& val, const Extend* ext )
    {
        typename std::underlying_type<T>::type tmp {};
        bool ret = this->decode_type( tmp, ext );
        if ( ret )
        {
            val = static_cast<T>( tmp );
        }
        return ret;
    }

    // 裸指针不支持
    template <class T>
    typename yy_enable_if<std::is_pointer<T>::value, bool>::type decode_type(
        T& val,
        const Extend* ext )
    {
        static_assert( !std::is_pointer<T>::value,
                       "yypack: not support pointer, use shared_ptr please" );
        (void)val;
        (void)ext;
        return false;
    }

    // type_spec 扩展点
    template <typename T>
    inline
        typename yy_enable_if<is_yypack_type_spec<Node, T>::value, bool>::type
        decode_type( T& val, const Extend* ext )
    {
        return _n.decode_type_spec( val, ext );
    }

    // 数组
    template <class T>
    bool decode_array( T* val, size_t N, const Extend* ext )
    {
        size_t mx = _n.Size( *this );
        mx        = mx > N ? N : mx;

        for ( size_t i = 0; i < mx; ++i )
        {
            this->at( i, ext ).decode_type( val[ i ], ext );
        }
        return true;
    }

    // char[] 按字符串处理
    bool decode_array( char* val, size_t N, const Extend* ext )
    {
        std::string str;
        bool ret = this->decode_type( str, ext );
        if ( ret )
        {
            size_t mx = str.length();
            mx        = mx > N - 1 ? N - 1 : mx;
            std::strncpy( val, str.data(), mx );
            val[ mx ] = '\0';
        }
        return ret;
    }

    template <class Vector>
    bool decode_vector( Vector& val, const Extend* ext )
    {
        size_t s = _n.Size( *this );
        val.resize( s );
        for ( size_t i = 0; i < s; ++i )
        {
            this->at( i, ext ).decode_type( val[ i ], ext );
        }
        return true;
    }

    template <class List, class Elem>
    bool decode_list( List& val, const Extend* ext )
    {
        size_t s = _n.Size( *this );
        val.clear();
        for ( size_t i = 0; i < s; ++i )
        {
            Elem _t {};
            this->at( i, ext ).decode_type( _t, ext );
            this->add_ele( val, _t );
        }
        return true;
    }

    template <class Map, class K, class V>
    bool decode_map( Map& val, const Extend* ext )
    {
        typename Node::YIterator iter;
        std::string key;
        Node tmp = _n.Next( *this, _n, iter, key );
        val.clear();
        while ( tmp )
        {
            K k {};
            V v {};
            if ( keyConvert( key, k )
                 && YYDecoder( this, key.c_str(), tmp ).decode_type( v, ext ) )
            {
                val[ k ] = v;
            }
            tmp = tmp.Next( *this, _n, iter, key );
        }
        return true;
    }

    // 容器添加元素
    template <class T>
    inline void add_ele( std::list<T>& val, T& t )
    {
        val.push_back( t );
    }

    template <class T>
    inline void add_ele( std::deque<T>& val, T& t )
    {
        val.push_back( t );
    }

    template <class T>
    inline void add_ele( std::set<T>& val, T& t )
    {
        val.insert( t );
    }

    template <class T>
    inline void add_ele( std::unordered_set<T>& val, T& t )
    {
        val.insert( t );
    }

    // map key 转换
    inline bool keyConvert( std::string& s, std::string& key )
    {
        key.swap( s );
        return true;
    }

    template <class T>
    typename yy_enable_if<std::is_enum<T>::value, bool>::type keyConvert(
        std::string& s,
        T& key )
    {
        typename std::underlying_type<T>::type tmp {};
        bool ret = Util::atoi( s, tmp );
        if ( ret )
        {
            key = static_cast<T>( tmp );
        }
        return ret;
    }

    template <class T>
    inline typename yy_enable_if<numeric<T>::is_integer, bool>::type keyConvert(
        std::string& s,
        T& key )
    {
        return Util::atoi( s, key );
    }

    // 数组下标访问
    decoder at( size_t i, const Extend* ext )
    {
        (void)ext;
        return YYDecoder( this, static_cast<int>( i ), _n.At( i ) );
    }

    // 错误路径拼接
    std::string path() const
    {
        std::vector<std::string> nodes;
        const decoder* tmp = this;
        while ( tmp )
        {
            std::string k;
            k.reserve( 32 );
            if ( nullptr != tmp->_k )
            {
                if ( nullptr != tmp->_p && nullptr != tmp->_p->_p )
                {
                    k.append( "." );
                }
                k.append( tmp->_k );
            }
            else if ( tmp->_i >= 0 )
            {
                k.append( "[" ).append( Util::itoa( tmp->_i ) ).append( "]" );
            }
            nodes.push_back( k );
            tmp = tmp->_p;
        }
        std::string p;
        p.reserve( 64 );
        for ( int i = static_cast<int>( nodes.size() ) - 1; i >= 0; --i )
        {
            p.append( nodes[ i ] );
        }
        return p;
    }

    const decoder* _p;
    const char* _k;
    int _i;
    Node _n;
};

}  // namespace yypack

#endif  // YY_YYPACK_DECODER_H
