/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   与 TopicMatcher::split 同构的文件内版本，供自由函数 is_valid_pattern
 * 使用。
 * @file    topic_matcher.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "topic_matcher.h"

#include <algorithm>
#include <cctype>

namespace yymw {
namespace core {
namespace {
bool is_multiseg( const std::string& s )
{
    return s == "**" || s == "#";
}

bool is_wild1( const std::string& s )
{
    return s == "*";
}

// 与 TopicMatcher::split 同构的文件内版本，供自由函数 is_valid_pattern 使用。
std::vector<std::string> split_local( const std::string& s )
{
    std::vector<std::string> out;
    std::size_t i = 0;
    if ( !s.empty() && s[ 0 ] == '/' )
    {
        i = 1;
    }
    std::string cur;
    for ( ; i <= s.size(); ++i )
    {
        if ( i == s.size() || s[ i ] == '/' )
        {
            out.push_back( cur );
            cur.clear();
        }
        else
        {
            cur.push_back( s[ i ] );
        }
    }
    return out;
}
}  // namespace

std::vector<std::string> TopicMatcher::split( const std::string& s )
{
    std::vector<std::string> out;
    std::size_t i = 0;
    // 允许前导 '/'：跳过之
    if ( !s.empty() && s[ 0 ] == '/' )
    {
        i = 1;
    }
    std::string cur;
    for ( ; i <= s.size(); ++i )
    {
        if ( i == s.size() || s[ i ] == '/' )
        {
            out.push_back( cur );
            cur.clear();
        }
        else
        {
            cur.push_back( s[ i ] );
        }
    }
    return out;
}

TopicMatcher::TopicMatcher( const std::string& pattern )
{
    compile( pattern );
}

void TopicMatcher::compile( const std::string& pattern )
{
    pattern_      = pattern;
    segs_         = split( pattern );
    has_multiseg_ = false;
    for ( const auto& s : segs_ )
    {
        if ( is_multiseg( s ) )
        {
            has_multiseg_ = true;
        }
    }
}

bool TopicMatcher::match( const std::string& topic ) const
{
    const std::vector<std::string> t = split( topic );
    const std::size_t n              = segs_.size();
    const std::size_t m              = t.size();
    // dp[j]：前 i 段 pattern 是否匹配前 j 段 topic
    std::vector<char> prev( m + 1, 0 ), cur( m + 1, 0 );
    prev[ 0 ] = 1;
    // 首个 pattern 段若为 **，可匹配零层，需初始化第 0 列累积
    for ( std::size_t i = 1; i <= n; ++i )
    {
        std::fill( cur.begin(), cur.end(), 0 );
        const std::string& p = segs_[ i - 1 ];
        if ( is_multiseg( p ) )
        {
            // ** 匹配零或多层：cur[0] = prev[0]（零层）
            cur[ 0 ] = prev[ 0 ];
            for ( std::size_t j = 1; j <= m; ++j )
            {
                cur[ j ] = prev[ j ] || cur[ j - 1 ];
            }
        }
        else
        {
            for ( std::size_t j = 1; j <= m; ++j )
            {
                if ( !prev[ j - 1 ] )
                {
                    continue;
                }
                if ( is_wild1( p ) )
                {
                    cur[ j ] = 1;  // * 恰好一层
                }
                else if ( p == t[ j - 1 ] )
                {
                    cur[ j ] = 1;
                }
            }
        }
        prev.swap( cur );
    }
    return prev[ m ] != 0;
}

bool TopicMatcher::matches( const std::string& pattern,
                            const std::string& topic )
{
    return TopicMatcher( pattern ).match( topic );
}

bool is_valid_exact_topic( const std::string& topic )
{
    if ( topic.empty() )
    {
        return false;
    }
    std::size_t start = ( topic[ 0 ] == '/' ) ? 1 : 0;
    if ( start >= topic.size() )
    {
        return false;
    }
    bool prev_slash = false;
    for ( std::size_t i = start; i < topic.size(); ++i )
    {
        char c = topic[ i ];
        if ( c == '/' )
        {
            if ( prev_slash )
            {
                return false;  // 连续 '/'
            }
            prev_slash = true;
        }
        else
        {
            prev_slash = false;
            if ( std::isspace( static_cast<unsigned char>( c ) ) )
            {
                return false;  // 段内空白
            }
        }
    }
    return !prev_slash;  // 不允许尾部 '/'
}

bool is_valid_pattern( const std::string& pattern )
{
    if ( pattern.empty() )
    {
        return false;
    }
    for ( const auto& seg : split_local( pattern ) )
    {
        if ( seg == "*" || seg == "**" || seg == "#" )
        {
            continue;
        }
        if ( seg.empty() )
        {
            return false;
        }
        // 段内出现通配字符但未整段使用（如 a*b）首版不支持
        if ( seg.find( '*' ) != std::string::npos
             || seg.find( '#' ) != std::string::npos )
        {
            return false;
        }
        for ( char c : seg )
        {
            if ( std::isspace( static_cast<unsigned char>( c ) ) )
            {
                return false;
            }
        }
    }
    return true;
}

}  // namespace core
}  // namespace yymw
