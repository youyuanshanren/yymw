/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   支持 '*' 匹配任意字符序列（含空）；用于节点名维度（如 "camera-*"）。
 * @file    acl_engine.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "acl_engine.h"

#if defined( _WIN32 )
#include <winsock2.h>
#include <ws2tcpip.h>  // InetPtonA / AF_INET
#else
#include <arpa/inet.h>
#endif
#include <cstdlib>
#include <cstring>
#if !defined( _WIN32 )
#include <sys/socket.h>  // AF_INET（QNX 的 <arpa/inet.h> 不传递引入）
#endif

#include "topic_matcher.h"

namespace yymw {
namespace core {
namespace {

bool ipv4ToU32( const std::string& ip, std::uint32_t& out )
{
    in_addr a {};
    if ( ::inet_pton( AF_INET, ip.c_str(), &a ) != 1 )
    {
        return false;
    }
    out = ntohl( a.s_addr );
    return true;
}

}  // namespace

void AclEngine::configure( const AclConfig& cfg )
{
    cfg_       = cfg;
    has_node_  = !cfg_.allow_nodes.empty() || !cfg_.deny_nodes.empty();
    has_cidr_  = !cfg_.allow_cidrs.empty() || !cfg_.deny_cidrs.empty();
    has_topic_ = !cfg_.allow_topics.empty() || !cfg_.deny_topics.empty();
}

bool AclEngine::wildcardMatch( const std::string& pattern,
                                const std::string& text )
{
    // 支持 '*' 匹配任意字符序列（含空）；用于节点名维度（如 "camera-*"）。
    const char* p      = pattern.c_str();
    const char* t      = text.c_str();
    const char* star_p = nullptr;
    const char* star_t = nullptr;
    while ( *t )
    {
        if ( *p == '*' )
        {
            star_p = p++;
            star_t = t;
        }
        else if ( *p == *t )
        {
            ++p;
            ++t;
        }
        else if ( star_p )
        {
            p = star_p + 1;
            t = ++star_t;
        }
        else
        {
            return false;
        }
    }
    while ( *p == '*' )
    {
        ++p;
    }
    return *p == '\0';
}

bool AclEngine::ipInCidr( const std::string& ip, const std::string& cidr )
{
    std::uint32_t ipv = 0;
    if ( !ipv4ToU32( ip, ipv ) )
    {
        return false;
    }
    std::string base = cidr;
    int bits         = 32;
    auto slash       = cidr.find( '/' );
    if ( slash != std::string::npos )
    {
        base = cidr.substr( 0, slash );
        bits = std::atoi( cidr.c_str() + slash + 1 );
        if ( bits < 0 || bits > 32 )
        {
            return false;
        }
    }
    std::uint32_t net = 0;
    if ( !ipv4ToU32( base, net ) )
    {
        return false;
    }
    if ( bits == 0 )
    {
        return true;
    }
    std::uint32_t mask = ~0u << ( 32 - bits );
    return ( ipv & mask ) == ( net & mask );
}

bool AclEngine::allowNode( const std::string& name ) const
{
    // deny 优先
    for ( auto& d : cfg_.deny_nodes )
    {
        if ( wildcardMatch( d, name ) )
        {
            return false;
        }
    }
    if ( !cfg_.allow_nodes.empty() )
    {
        for ( auto& a : cfg_.allow_nodes )
        {
            if ( wildcardMatch( a, name ) )
            {
                return true;
            }
        }
        return false;  // allow 非空且未命中 → 拒绝
    }
    return true;
}

bool AclEngine::allowPeerIp( const std::string& ip ) const
{
    for ( auto& d : cfg_.deny_cidrs )
    {
        if ( ipInCidr( ip, d ) )
        {
            return false;
        }
    }
    if ( !cfg_.allow_cidrs.empty() )
    {
        for ( auto& a : cfg_.allow_cidrs )
        {
            if ( ipInCidr( ip, a ) )
            {
                return true;
            }
        }
        return false;
    }
    return true;
}

bool AclEngine::allowTopic( const std::string& topic ) const
{
    for ( auto& d : cfg_.deny_topics )
    {
        if ( TopicMatcher::matches( d, topic ) )
        {
            return false;
        }
    }
    if ( !cfg_.allow_topics.empty() )
    {
        for ( auto& a : cfg_.allow_topics )
        {
            if ( TopicMatcher::matches( a, topic ) )
            {
                return true;
            }
        }
        return false;
    }
    return true;
}

bool AclEngine::allowPeer( const std::string& name,
                            const std::string& ip ) const
{
    return allowNode( name ) && allowPeerIp( ip );
}

}  // namespace core
}  // namespace yymw
