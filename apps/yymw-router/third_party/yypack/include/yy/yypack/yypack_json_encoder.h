/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   JsonWriter / JsonEncoder：基于 nlohmann/json 的 JSON 编码后端
 * @file    yypack_json_encoder.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-18
 * **********************************************************************
 * @remarks
 * - 使用 nlohmann::ordered_json 作为中间对象树，保留结构体声明顺序；
 * - 通过 YYEncoder<JsonWriter> 驱动通用编码逻辑（OE/EN 由 YYEncoder 判定）；
 * - 支持紧凑输出与 pretty 输出（indentCount / indentChar）；
 * - SL FLAG：ArrayBegin 时按 JSON 路径记录单行数组，pretty 输出时数组
 *   以紧凑单行形式输出，其余对象正常换行缩进；
 * - 标量转义与数值格式化复用 nlohmann dump()；NaN/Inf 遵循 nlohmann 默认
 *   严格 JSON 行为；maxDecimalPlaces 参数保留但不生效。
 ************************************************************************/
#ifndef YY_YYPACK_JSON_ENCODER_H
#define YY_YYPACK_JSON_ENCODER_H

#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "yypack_config.h"
#include "yypack_encoder.h"
#include "yypack_extend.h"
#include "yypack_numeric.h"
#include "yypack_traits.h"

#include "yy/YJson.h"

namespace yypack {

/************************************************************************
 * @brief   JSON 写入器：实现 YYEncoder<Writer> 的 Writer 接口
 ************************************************************************/
class JsonWriter : private yy_noncopyable
{
public:
    using ValueType = nlohmann::ordered_json;

    static constexpr bool support_null = true;

    JsonWriter( int indentCount      = -1,
                char indentChar      = ' ',
                int maxDecimalPlaces = -1 )
        : _indentCount( indentCount )
        , _indentChar( indentChar )
        , _maxDecimalPlaces( maxDecimalPlaces )
    {
    }

    ~JsonWriter() = default;

    static const char* Name() { return "json"; }

    const char* IndexKey( size_t index )
    {
        (void)index;
        return nullptr;
    }

    std::string String() const
    {
        if ( _indentCount < 0 )
        {
            return _root.dump();
        }
        std::string out;
        dumpValue( _root, std::string(), 0, out );
        return out;
    }

public:
    void ArrayBegin( const char* key, const Extend* ext )
    {
        Child c = childSlot( key );
        *c.slot = ValueType::array();
        _stack.push_back( Frame { c.slot, c.path } );
        if ( ( Extend::Flag( ext ) & YY_PACK_FLAG_SL ) != 0 )
        {
            _singleLinePaths.insert( c.path );
        }
    }

    void ArrayEnd( const char* key, const Extend* ext )
    {
        (void)key;
        (void)ext;
        if ( !_stack.empty() )
        {
            _stack.pop_back();
        }
    }

    void ObjectBegin( const char* key, const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = ValueType::object();
        _stack.push_back( Frame { c.slot, c.path } );
    }

    void ObjectEnd( const char* key, const Extend* ext )
    {
        (void)key;
        (void)ext;
        if ( !_stack.empty() )
        {
            _stack.pop_back();
        }
    }

    bool WriteNull( const char* key, const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = nullptr;
        return true;
    }

    bool encode_bool( const char* key, const bool& val, const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = val;
        return true;
    }

    bool encode_string( const char* key,
                        const char* val,
                        size_t length,
                        const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = std::string( val, length );
        return true;
    }

    bool encode_string( const char* key,
                        const std::string& val,
                        const Extend* ext )
    {
        return encode_string( key, val.data(), val.length(), ext );
    }

    template <typename T>
    typename yy_enable_if<numeric<T>::is_integer && numeric<T>::is_signed,
                          bool>::type
    encode_number( const char* key, const T& val, const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = static_cast<int64_t>( val );
        return true;
    }

    template <typename T>
    typename yy_enable_if<numeric<T>::is_integer && !numeric<T>::is_signed,
                          bool>::type
    encode_number( const char* key, const T& val, const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = static_cast<uint64_t>( val );
        return true;
    }

    template <typename T>
    typename yy_enable_if<numeric<T>::is_float, bool>::type
    encode_number( const char* key, const T& val, const Extend* ext )
    {
        (void)ext;
        Child c = childSlot( key );
        *c.slot = static_cast<double>( val );
        return true;
    }

private:
    struct Frame
    {
        ValueType* container;
        std::string path;
    };

    struct Child
    {
        ValueType* slot;
        std::string path;
    };

    static std::string escapeKey( const std::string& key )
    {
        std::string out;
        out.reserve( key.size() + 4 );
        for ( char ch : key )
        {
            if ( ch == '~' )
            {
                out += "~0";
            }
            else if ( ch == '/' )
            {
                out += "~1";
            }
            else
            {
                out += ch;
            }
        }
        return out;
    }

    Child childSlot( const char* key )
    {
        if ( _stack.empty() )
        {
            return Child { &_root, std::string() };
        }

        Frame& parent        = _stack.back();
        ValueType* container = parent.container;

        if ( container->is_object() )
        {
            std::string k    = ( key != nullptr ) ? std::string( key )
                                                  : std::string();
            ValueType& slot  = ( *container )[ k ];
            std::string path = parent.path + "/" + escapeKey( k );
            return Child { &slot, path };
        }

        // 数组元素
        container->push_back( ValueType() );
        size_t idx       = container->size() - 1;
        std::string path = parent.path + "/" + std::to_string( idx );
        return Child { &container->back(), path };
    }

    void appendIndent( std::string& out, int depth ) const
    {
        if ( _indentCount <= 0 || depth <= 0 )
        {
            return;
        }
        out.append( static_cast<size_t>( depth ) * _indentCount, _indentChar );
    }

    void appendNewline( std::string& out, int depth ) const
    {
        out.push_back( '\n' );
        appendIndent( out, depth );
    }

    void dumpValue( const ValueType& j,
                    const std::string& path,
                    int depth,
                    std::string& out ) const
    {
        if ( j.is_object() )
        {
            if ( j.empty() )
            {
                out += "{}";
                return;
            }
            out += '{';
            bool first = true;
            for ( auto it = j.begin(); it != j.end(); ++it )
            {
                if ( !first )
                {
                    out += ',';
                }
                first = false;
                appendNewline( out, depth + 1 );
                out += ValueType( it.key() ).dump();
                out += ": ";
                dumpValue( it.value(),
                           path + "/" + escapeKey( it.key() ),
                           depth + 1,
                           out );
            }
            appendNewline( out, depth );
            out += '}';
            return;
        }

        if ( j.is_array() )
        {
            if ( j.empty() )
            {
                out += "[]";
                return;
            }
            if ( _singleLinePaths.find( path ) != _singleLinePaths.end() )
            {
                out += '[';
                bool first = true;
                for ( const auto& elem : j )
                {
                    if ( !first )
                    {
                        out += ", ";
                    }
                    first = false;
                    out += elem.dump();
                }
                out += ']';
                return;
            }
            out += '[';
            bool first = true;
            size_t idx = 0;
            for ( auto it = j.begin(); it != j.end(); ++it, ++idx )
            {
                if ( !first )
                {
                    out += ',';
                }
                first = false;
                appendNewline( out, depth + 1 );
                dumpValue(
                    *it, path + "/" + std::to_string( idx ), depth + 1, out );
            }
            appendNewline( out, depth );
            out += ']';
            return;
        }

        out += j.dump();
    }

    ValueType _root;
    std::vector<Frame> _stack;
    std::set<std::string> _singleLinePaths;
    int _indentCount;
    char _indentChar;
    int _maxDecimalPlaces;
};

/************************************************************************
 * @brief   JSON 编码便捷类（包装 JsonWriter + YYEncoder）
 ************************************************************************/
class JsonEncoder
{
public:
    JsonEncoder()
        : _indentCount( -1 )
        , _indentChar( ' ' )
        , _maxDecimalPlaces( -1 )
    {
    }

    JsonEncoder( int indentCount, char indentChar, int maxDecimalPlaces = -1 )
        : _indentCount( indentCount )
        , _indentChar( indentChar )
        , _maxDecimalPlaces( maxDecimalPlaces )
    {
    }

    void SetMaxDecimalPlaces( int maxDecimalPlaces )
    {
        _maxDecimalPlaces = maxDecimalPlaces;
    }

    template <class T>
    std::string encode( const T& val )
    {
        JsonWriter wr( _indentCount, _indentChar, _maxDecimalPlaces );
        YYEncoder<JsonWriter> en( wr );
        en.encode( nullptr, val, nullptr );
        return wr.String();
    }

private:
    int _indentCount;
    char _indentChar;
    int _maxDecimalPlaces;
};

}  // namespace yypack

#endif  // YY_YYPACK_JSON_ENCODER_H
