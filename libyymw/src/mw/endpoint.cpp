/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   ipc//tmp/x.sock → rest 以 '/' 开头即完整路径
 * @file    endpoint.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/endpoint.h"

#include <cctype>
#include <cstdlib>

namespace yymw {
namespace {

TransportKind kind_from_scheme( const std::string& s )
{
    if ( s == "tcp" )
    {
        return TransportKind::Tcp;
    }
    if ( s == "udp" )
    {
        return TransportKind::Udp;
    }
    if ( s == "mcast" || s == "multicast" )
    {
        return TransportKind::Multicast;
    }
    if ( s == "bcast" || s == "broadcast" )
    {
        return TransportKind::Broadcast;
    }
    if ( s == "ipc" || s == "unix" )
    {
        return TransportKind::Ipc;
    }
    if ( s == "ws" || s == "websocket" )
    {
        return TransportKind::WebSocket;
    }
    if ( s == "shm" )
    {
        return TransportKind::Shm;
    }
    return TransportKind::Unknown;
}

bool parse_port( const std::string& text, std::uint16_t& out )
{
    if ( text.empty() || text.size() > 5 )
    {
        return false;
    }
    long v = std::strtol( text.c_str(), nullptr, 10 );
    if ( v < 0 || v > 65535 )
    {
        return false;
    }
    out = static_cast<std::uint16_t>( v );
    return true;
}

}  // namespace

Endpoint Endpoint::parse( const std::string& text )
{
    Endpoint ep;
    const std::size_t slash = text.find( '/' );
    if ( slash == std::string::npos )
    {
        return ep;  // Unknown
    }
    std::string scheme = text.substr( 0, slash );
    for ( char& c : scheme )
    {
        c = static_cast<char>(
            std::tolower( static_cast<unsigned char>( c ) ) );
    }
    ep.kind = kind_from_scheme( scheme );
    if ( ep.kind == TransportKind::Unknown )
    {
        return ep;
    }

    std::string rest = text.substr( slash + 1 );

    if ( ep.kind == TransportKind::Ipc )
    {
        // ipc//tmp/x.sock  →  rest 以 '/' 开头即完整路径
        ep.path = rest;
        if ( ep.path.empty() )
        {
            ep.kind = TransportKind::Unknown;
        }
        return ep;
    }

    if ( ep.kind == TransportKind::Shm )
    {
        ep.host = rest;  // 域名
        if ( ep.host.empty() )
        {
            ep.kind = TransportKind::Unknown;
        }
        return ep;
    }

    // 网络类：host[:port][@if=iface]，也接受 |iface= 形式
    std::string hostport = rest;
    const std::size_t at = hostport.find_first_of( "@|" );
    if ( at != std::string::npos )
    {
        std::string tail = hostport.substr( at + 1 );
        hostport         = hostport.substr( 0, at );
        if ( tail.rfind( "if=", 0 ) == 0 )
        {
            ep.iface = tail.substr( 3 );
        }
        else if ( tail.rfind( "iface=", 0 ) == 0 )
        {
            ep.iface = tail.substr( 6 );
        }
        else
        {
            ep.iface = tail;
        }
    }

    const std::size_t colon = hostport.rfind( ':' );
    if ( colon == std::string::npos )
    {
        ep.host = hostport;
    }
    else
    {
        ep.host = hostport.substr( 0, colon );
        if ( !parse_port( hostport.substr( colon + 1 ), ep.port ) )
        {
            ep.kind = TransportKind::Unknown;
            return ep;
        }
    }
    return ep;
}

std::string Endpoint::to_string() const
{
    if ( !ok() )
    {
        return {};
    }
    std::string s;
    switch ( kind )
    {
        case TransportKind::Tcp :
            s = "tcp/";
            break;
        case TransportKind::Udp :
            s = "udp/";
            break;
        case TransportKind::Multicast :
            s = "mcast/";
            break;
        case TransportKind::Broadcast :
            s = "bcast/";
            break;
        case TransportKind::Ipc :
            return "ipc/" + path;
        case TransportKind::WebSocket :
            s = "ws/";
            break;
        case TransportKind::Shm :
            return "shm/" + host;
        default :
            return {};
    }
    s += host;
    s += ":" + std::to_string( port );
    if ( !iface.empty() )
    {
        s += "@if=" + iface;
    }
    return s;
}

}  // namespace yymw
