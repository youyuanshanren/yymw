/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   JsonNode / JsonDecoder：基于 nlohmann/json 的 JSON 解码后端
 * @file    yypack_json_decoder.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-18
 * **********************************************************************
 * @remarks
 * - JsonNode 持有 const yy::json*，实现 YYDecoder<Node> 所需接口；
 * - 缺失 optional 字段返回无效节点（不抛异常）；M 缺失、类型不符、
 *   JSON 语法错误抛 std::runtime_error（带路径/错误描述）；
 * - 低层 JsonDecoder 抛异常；对外便捷 API 位于 yypack_json_pack.h，
 *   使用 try/catch 转 bool + err 字符串。
 ************************************************************************/
#ifndef YY_YYPACK_JSON_DECODER_H
#define YY_YYPACK_JSON_DECODER_H

#include <cstddef>
#include <stdexcept>
#include <string>

#include "yypack_config.h"
#include "yypack_decoder.h"
#include "yypack_extend.h"
#include "yypack_numeric.h"
#include "yypack_traits.h"
#include "yypack_util.h"

#include "yy/YJson.h"

namespace yypack {

/************************************************************************
 * @brief   JSON 节点适配器
 ************************************************************************/
class JsonNode
{
public:
    typedef YYDecoder<JsonNode> decoder;
    typedef yy::json::const_iterator YIterator;

    explicit JsonNode( const yy::json* val = nullptr )
        : v( val )
    {
    }

    static const char* Name() { return "json"; }

    operator bool() const { return v != nullptr; }

    bool IsNull() const { return v != nullptr && v->is_null(); }

    JsonNode Find( decoder& de, const char* key, const Extend* ext )
    {
        (void)ext;
        if ( v == nullptr || v->is_null() )
        {
            return JsonNode();
        }
        if ( !v->is_object() )
        {
            de.decode_exception( "not object", nullptr );
        }
        if ( key == nullptr )
        {
            return JsonNode();
        }
        auto iter = v->find( key );
        if ( iter != v->end() )
        {
            return JsonNode( &( *iter ) );
        }
        return JsonNode();
    }

    size_t Size( decoder& de )
    {
        if ( v == nullptr || v->is_null() )
        {
            return 0;
        }
        if ( !v->is_array() )
        {
            de.decode_exception( "not array", nullptr );
        }
        return v->size();
    }

    JsonNode At( size_t index )
    {
        if ( v == nullptr || !v->is_array() || index >= v->size() )
        {
            return JsonNode();
        }
        return JsonNode( &( ( *v )[ index ] ) );
    }

    JsonNode Next( decoder& de,
                   const JsonNode& parent,
                   YIterator& iter,
                   std::string& key )
    {
        if ( parent.v == nullptr || !parent.v->is_object() )
        {
            de.decode_exception( "not object", nullptr );
        }

        if ( v != parent.v )
        {
            ++iter;
        }
        else
        {
            iter = parent.v->begin();
        }

        if ( iter != parent.v->end() )
        {
            key = iter.key();
            return JsonNode( &( *iter ) );
        }

        return JsonNode();
    }

    bool Get( decoder& de, std::string& val, const Extend* ext )
    {
        (void)ext;
        if ( v == nullptr )
        {
            return false;
        }
        if ( v->is_string() )
        {
            val = v->get<std::string>();
        }
        else if ( !v->is_null() )
        {
            de.decode_exception( "not string", nullptr );
        }
        return true;
    }

    bool Get( decoder& de, bool& val, const Extend* ext )
    {
        (void)ext;
        if ( v == nullptr )
        {
            return false;
        }
        if ( v->is_boolean() )
        {
            val = v->get<bool>();
        }
        else if ( v->is_number_integer() )
        {
            val = v->is_number_unsigned() ? ( v->get<uint64_t>() != 0 )
                                          : ( v->get<int64_t>() != 0 );
        }
        else if ( v->is_null() )
        {
            val = false;
        }
        else
        {
            de.decode_exception( "not bool or integer", nullptr );
        }
        return true;
    }

    template <class T>
    typename yy_enable_if<numeric<T>::is_integer, bool>::type
    Get( decoder& de, T& val, const Extend* ext )
    {
        (void)ext;
        if ( v == nullptr )
        {
            return false;
        }
        if ( v->is_null() )
        {
            val = 0;
        }
        else if ( v->is_number_integer() )
        {
            if ( v->is_number_unsigned() )
            {
                val = static_cast<T>( v->get<uint64_t>() );
            }
            else
            {
                val = static_cast<T>( v->get<int64_t>() );
            }
        }
        else
        {
            de.decode_exception( "not integer", nullptr );
        }
        return true;
    }

    template <class T>
    typename yy_enable_if<numeric<T>::is_float, bool>::type
    Get( decoder& de, T& val, const Extend* ext )
    {
        (void)ext;
        if ( v == nullptr )
        {
            return false;
        }
        if ( v->is_number() )
        {
            val = static_cast<T>( v->get<double>() );
        }
        else if ( v->is_null() )
        {
            val = 0;
        }
        else
        {
            de.decode_exception( "not number", nullptr );
        }
        return true;
    }

private:
    const yy::json* v;
};

/************************************************************************
 * @brief   JSON 解码器
 ************************************************************************/
class JsonDecoder
{
public:
    template <class T>
    bool decode( const std::string& str, T& val )
    {
        yy::json doc;
        if ( !this->parse( str, doc ) )
        {
            return false;
        }
        return this->decode( doc, val );
    }

    template <class T>
    bool decode( const yy::json& doc, T& val )
    {
        JsonNode node( &doc );
        (void)YYDecoder<JsonNode>(
            nullptr, static_cast<const char*>( nullptr ), node )
            .decode( val, nullptr );
        return true;
    }

    template <class T>
    bool decode_file( const std::string& fname, T& val )
    {
        std::string data;
        Util::readfile( fname, data );
        return this->decode( data, val );
    }

private:
    bool parse( const std::string& data, yy::json& doc )
    {
        std::string err;
        if ( !yy::jsonParse( data, doc, &err ) )
        {
            throw std::runtime_error( "Parse json fail. err=" + err );
        }
        return true;
    }
};

}  // namespace yypack

#endif  // YY_YYPACK_JSON_DECODER_H
