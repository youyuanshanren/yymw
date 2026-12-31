/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack 通用工具：文件读取 / 字符串分割 / 数值与字符串互转
 * @file    yypack_util.h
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
 * - Util 提供文件读取（失败抛 std::runtime_error）、按单字符 / 按子串分割
 *   （均支持最大分割次数 n）、整数与字符串互转等底层工具；
 * - cmp_str 为 std::map<const char*, ...> 提供按内容比较的排序器；
 * - 命名空间由 xpack 改为 yypack，宏前缀同步改为 YY_PACK_ / YYPACK_。
 ************************************************************************/

#ifndef YY_YYPACK_UTIL_H
#define YY_YYPACK_UTIL_H

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "yypack_numeric.h"
#include "yypack_traits.h"

namespace yypack {

/************************************************************************
 * @brief   const char* 比较器（供 std::map<const char*, ...> 使用）
 ************************************************************************/
struct cmp_str
{
    bool operator()( char const* a, char const* b ) const
    {
        return std::strcmp( a, b ) < 0;
    }
};

/************************************************************************
 * @brief   通用工具集合
 ************************************************************************/
class Util
{
public:
    /************************************************************************
     * @brief   读取整个文件到字符串
     * @param   fname 文件路径
     * @param   data 输出内容
     * @return  true 表示读取成功（失败时抛 std::runtime_error）
     ************************************************************************/
    static bool readfile( const std::string& fname, std::string& data )
    {
        std::ifstream fs( fname.c_str(), std::ifstream::binary );
        if ( !fs )
        {
            std::string err = "Open file[" + fname + "] fail.";
            throw std::runtime_error( err );
        }
        std::string tmp( ( std::istreambuf_iterator<char>( fs ) ),
                         std::istreambuf_iterator<char>() );
        data.swap( tmp );
        return true;
    }

    /************************************************************************
     * @brief   按单字符分割字符串
     * @param   slice 输出各段
     * @param   str 输入字符串
     * @param   c 分隔字符
     * @param   n 最多分割次数（<0 表示全部分割；>0 时最多产生 n+1 段）
     * @return  产生的段数
     ************************************************************************/
    static size_t split( std::vector<std::string>& slice,
                         const std::string& str,
                         char c,
                         int n = -1 )
    {
        size_t last = 0;
        size_t pos  = 0;
        int cnt     = 0;
        while ( std::string::npos != ( pos = str.find( c, last ) ) )
        {
            slice.push_back( str.substr( last, pos - last ) );
            last = pos + 1;
            ++cnt;
            if ( n > 0 && n >= cnt )
            {
                break;
            }
        }

        slice.push_back( str.substr( last ) );
        return slice.size();
    }

    /************************************************************************
     * @brief   按子串分割字符串
     ************************************************************************/
    static size_t split( std::vector<std::string>& slice,
                         const std::string& str,
                         const std::string& sp,
                         int n = -1 )
    {
        size_t last = 0;
        size_t pos  = 0;
        size_t len  = sp.length();
        if ( len == 0 )
        {
            slice.push_back( str );
            return 1;
        }
        int cnt = 0;
        while ( std::string::npos != ( pos = str.find( sp, last ) ) )
        {
            slice.push_back( str.substr( last, pos - last ) );
            last = pos + len;
            ++cnt;
            if ( n > 0 && n >= cnt )
            {
                break;
            }
        }

        slice.push_back( str.substr( last ) );
        return slice.size();
    }

    /************************************************************************
     * @brief   整数转字符串（十进制）
     ************************************************************************/
    template <class T>
    static typename yy_enable_if<numeric<T>::is_integer, std::string>::type
    itoa( const T& val )
    {
        return std::to_string( val );
    }

    /************************************************************************
     * @brief   枚举转字符串（按底层整型）
     ************************************************************************/
    template <class E>
    static typename yy_enable_if<std::is_enum<E>::value, std::string>::type
    itoa( const E& val )
    {
        return itoa(
            static_cast<typename std::underlying_type<E>::type>( val ) );
    }

    /************************************************************************
     * @brief   字符串转枚举（按底层整型解析）
     ************************************************************************/
    template <class E>
    static typename yy_enable_if<std::is_enum<E>::value, bool>::type atoi(
        const std::string& key,
        E& val )
    {
        typename std::underlying_type<E>::type tmp {};
        bool ret = atoi( key, tmp );
        if ( ret )
        {
            val = static_cast<E>( tmp );
        }
        return ret;
    }

    /************************************************************************
     * @brief   十进制字符串转整数（失败返回 false，不修改 val）
     ************************************************************************/
    template <class T>
    static typename yy_enable_if<numeric<T>::is_integer, bool>::type atoi(
        const std::string& s,
        T& val )
    {
        if ( s.empty() )
        {
            return false;
        }

        T tmp    = 0;
        size_t i = 0;
        if ( s[ 0 ] == '-' )
        {
            if ( s.length() == 1 )
            {
                return false;
            }
            else if ( s.length() > 2 && s[ 1 ] == '0' )
            {
                return false;
            }

            for ( i = 1; i < s.length(); ++i )
            {
                if ( s[ i ] >= '0' && s[ i ] <= '9' )
                {
                    T _c = static_cast<T>( tmp * 10 - ( s[ i ] - '0' ) );
                    if ( _c < tmp )
                    {
                        tmp = _c;
                    }
                    else if ( i > 1 )
                    {
                        return false;  // overflow
                    }
                }
                else
                {
                    return false;
                }
            }
        }
        else
        {
            if ( s[ 0 ] == '+' )
            {
                ++i;
            }
            if ( i < s.length() && s[ i ] == '0' && i + 1 < s.length() )
            {
                return false;
            }
            for ( ; i < s.length(); ++i )
            {
                if ( s[ i ] >= '0' && s[ i ] <= '9' )
                {
                    T _c = static_cast<T>( tmp * 10 + ( s[ i ] - '0' ) );
                    if ( _c > tmp )
                    {
                        tmp = _c;
                    }
                    else if ( i > 0 )
                    {
                        return false;  // overflow
                    }
                }
                else
                {
                    return false;
                }
            }
        }

        val = tmp;
        return true;
    }

    /************************************************************************
     * @brief   十进制 C 字符串转整数
     ************************************************************************/
    template <class T>
    static typename yy_enable_if<numeric<T>::is_integer, bool>::type atoi(
        const char* s,
        T& val )
    {
        if ( nullptr == s )
        {
            return false;
        }
        std::string tmp( s );
        return atoi( tmp, val );
    }
};

template <class T>
using yy_shared_ptr = std::shared_ptr<T>;

}  // namespace yypack

#endif  // YY_YYPACK_UTIL_H
