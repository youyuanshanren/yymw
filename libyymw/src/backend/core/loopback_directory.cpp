/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Loopback Directory：注册表不可用时的本机成员引导目录实现
 * @file    loopback_directory.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * 线协议：4 字节小端长度前缀 + UTF-8 JSON（单帧上限 1MB）。
 * 消息：REGISTER（Follower -> Leader，周期心跳+全量自描述刷新）、
 *       WELCOME / SNAPSHOT（Leader -> Follower，全量成员快照）。
 * 默认 127.0.0.1 loopback TCP；abstract_uds 仅 Linux/Android。
 ************************************************************************/

#include "loopback_directory.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <utility>

#include "../../pal/pal_socket.h"
#include "../../pal/pal_time.h"
#include "common.h"

#if !defined( _WIN32 )
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace yymw {
namespace core {
namespace {

constexpr const char* kMagic      = "YYMW-LDB";
constexpr int kProtocolVersion    = 1;
constexpr std::size_t kMaxFrame   = 1024 * 1024;
constexpr std::uint64_t kMaxMember = 4096;

std::string randomJitterHex()
{
    return Uuid::random().hex();
}

std::uint32_t fnv1a32( const std::string& s )
{
    std::uint32_t h = 2166136261u;
    for ( unsigned char c : s )
    {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

// ---- 极简 JSON 读写（内部协议，无第三方依赖）----
std::string jsonEscape( const std::string& in )
{
    std::string out;
    out.reserve( in.size() + 8 );
    for ( unsigned char c : in )
    {
        switch ( c )
        {
            case '"' :
                out += "\\\"";
                break;
            case '\\' :
                out += "\\\\";
                break;
            case '\n' :
                out += "\\n";
                break;
            case '\r' :
                out += "\\r";
                break;
            case '\t' :
                out += "\\t";
                break;
            default :
                if ( c < 0x20 )
                {
                    char buf[ 8 ];
                    std::snprintf( buf, sizeof( buf ), "\\u%04x", c );
                    out += buf;
                }
                else
                {
                    out.push_back( static_cast<char>( c ) );
                }
                break;
        }
    }
    return out;
}

struct JVal
{
    enum Type
    {
        Null,
        Bool,
        Num,
        Str,
        Arr,
        Obj
    };
    Type type      = Null;
    bool b         = false;
    double n       = 0.0;
    std::string s;
    std::vector<JVal> a;
    std::vector<std::pair<std::string, JVal>> o;

    const JVal* get( const char* key ) const
    {
        if ( type != Obj )
        {
            return nullptr;
        }
        for ( const auto& kv : o )
        {
            if ( kv.first == key )
            {
                return &kv.second;
            }
        }
        return nullptr;
    }
};

struct JsonParser
{
    const std::string& text;
    std::size_t pos = 0;

    void skipWs()
    {
        while ( pos < text.size()
                && ( text[ pos ] == ' ' || text[ pos ] == '\t'
                     || text[ pos ] == '\r' || text[ pos ] == '\n' ) )
        {
            ++pos;
        }
    }

    bool parseValue( JVal& out, int depth )
    {
        if ( depth > 32 )
        {
            return false;
        }
        skipWs();
        if ( pos >= text.size() )
        {
            return false;
        }
        const char c = text[ pos ];
        if ( c == '{' )
        {
            return parseObject( out, depth );
        }
        if ( c == '[' )
        {
            return parseArray( out, depth );
        }
        if ( c == '"' )
        {
            out.type = JVal::Str;
            return parseString( out.s );
        }
        if ( c == 't' && text.compare( pos, 4, "true" ) == 0 )
        {
            pos += 4;
            out.type = JVal::Bool;
            out.b    = true;
            return true;
        }
        if ( c == 'f' && text.compare( pos, 5, "false" ) == 0 )
        {
            pos += 5;
            out.type = JVal::Bool;
            out.b    = false;
            return true;
        }
        if ( c == 'n' && text.compare( pos, 4, "null" ) == 0 )
        {
            pos += 4;
            out.type = JVal::Null;
            return true;
        }
        if ( c == '-' || ( c >= '0' && c <= '9' ) )
        {
            char* end = nullptr;
            out.n     = std::strtod( text.c_str() + pos, &end );
            if ( end == text.c_str() + pos )
            {
                return false;
            }
            pos      = static_cast<std::size_t>( end - text.c_str() );
            out.type = JVal::Num;
            return true;
        }
        return false;
    }

    bool parseString( std::string& out )
    {
        if ( pos >= text.size() || text[ pos ] != '"' )
        {
            return false;
        }
        ++pos;
        while ( pos < text.size() )
        {
            char c = text[ pos++ ];
            if ( c == '"' )
            {
                return true;
            }
            if ( c != '\\' )
            {
                out.push_back( c );
                continue;
            }
            if ( pos >= text.size() )
            {
                return false;
            }
            char e = text[ pos++ ];
            switch ( e )
            {
                case '"' :
                    out.push_back( '"' );
                    break;
                case '\\' :
                    out.push_back( '\\' );
                    break;
                case '/' :
                    out.push_back( '/' );
                    break;
                case 'b' :
                    out.push_back( '\b' );
                    break;
                case 'f' :
                    out.push_back( '\f' );
                    break;
                case 'n' :
                    out.push_back( '\n' );
                    break;
                case 'r' :
                    out.push_back( '\r' );
                    break;
                case 't' :
                    out.push_back( '\t' );
                    break;
                case 'u' :
                {
                    if ( pos + 4 > text.size() )
                    {
                        return false;
                    }
                    std::uint32_t cp = 0;
                    for ( int i = 0; i < 4; ++i )
                    {
                        char h = text[ pos++ ];
                        cp <<= 4;
                        if ( h >= '0' && h <= '9' )
                        {
                            cp |= static_cast<std::uint32_t>( h - '0' );
                        }
                        else if ( h >= 'a' && h <= 'f' )
                        {
                            cp |= static_cast<std::uint32_t>( h - 'a' + 10 );
                        }
                        else if ( h >= 'A' && h <= 'F' )
                        {
                            cp |= static_cast<std::uint32_t>( h - 'A' + 10 );
                        }
                        else
                        {
                            return false;
                        }
                    }
                    // 仅需覆盖 ASCII 控制字符；其余按 UTF-8 编码
                    if ( cp < 0x80 )
                    {
                        out.push_back( static_cast<char>( cp ) );
                    }
                    else if ( cp < 0x800 )
                    {
                        out.push_back(
                            static_cast<char>( 0xC0 | ( cp >> 6 ) ) );
                        out.push_back(
                            static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
                    }
                    else
                    {
                        out.push_back(
                            static_cast<char>( 0xE0 | ( cp >> 12 ) ) );
                        out.push_back( static_cast<char>(
                            0x80 | ( ( cp >> 6 ) & 0x3F ) ) );
                        out.push_back(
                            static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
                    }
                    break;
                }
                default :
                    return false;
            }
        }
        return false;
    }

    bool parseArray( JVal& out, int depth )
    {
        ++pos;  // '['
        out.type = JVal::Arr;
        skipWs();
        if ( pos < text.size() && text[ pos ] == ']' )
        {
            ++pos;
            return true;
        }
        while ( pos < text.size() )
        {
            JVal v;
            if ( !parseValue( v, depth + 1 ) )
            {
                return false;
            }
            out.a.push_back( std::move( v ) );
            skipWs();
            if ( pos >= text.size() )
            {
                return false;
            }
            if ( text[ pos ] == ',' )
            {
                ++pos;
                continue;
            }
            if ( text[ pos ] == ']' )
            {
                ++pos;
                return true;
            }
            return false;
        }
        return false;
    }

    bool parseObject( JVal& out, int depth )
    {
        ++pos;  // '{'
        out.type = JVal::Obj;
        skipWs();
        if ( pos < text.size() && text[ pos ] == '}' )
        {
            ++pos;
            return true;
        }
        while ( pos < text.size() )
        {
            skipWs();
            std::string key;
            if ( !parseString( key ) )
            {
                return false;
            }
            skipWs();
            if ( pos >= text.size() || text[ pos ] != ':' )
            {
                return false;
            }
            ++pos;
            JVal v;
            if ( !parseValue( v, depth + 1 ) )
            {
                return false;
            }
            out.o.emplace_back( std::move( key ), std::move( v ) );
            skipWs();
            if ( pos >= text.size() )
            {
                return false;
            }
            if ( text[ pos ] == ',' )
            {
                ++pos;
                continue;
            }
            if ( text[ pos ] == '}' )
            {
                ++pos;
                return true;
            }
            return false;
        }
        return false;
    }
};

bool parseJson( const std::string& text, JVal& out )
{
    JsonParser p { text, 0 };
    if ( !p.parseValue( out, 0 ) )
    {
        return false;
    }
    p.skipWs();
    return p.pos == text.size();
}

std::string getStr( const JVal& obj, const char* key )
{
    const JVal* v = obj.get( key );
    return ( v != nullptr && v->type == JVal::Str ) ? v->s : std::string();
}

std::uint64_t getU64( const JVal& obj, const char* key )
{
    const JVal* v = obj.get( key );
    if ( v != nullptr && v->type == JVal::Num && v->n >= 0.0 )
    {
        return static_cast<std::uint64_t>( v->n );
    }
    return 0;
}

std::vector<std::string> getStrArray( const JVal& obj, const char* key )
{
    std::vector<std::string> out;
    const JVal* v = obj.get( key );
    if ( v != nullptr && v->type == JVal::Arr )
    {
        out.reserve( v->a.size() );
        for ( const auto& e : v->a )
        {
            if ( e.type == JVal::Str )
            {
                out.push_back( e.s );
            }
        }
    }
    return out;
}

std::string encodeStrArray( const std::vector<std::string>& arr )
{
    std::string out = "[";
    for ( std::size_t i = 0; i < arr.size(); ++i )
    {
        if ( i != 0 )
        {
            out += ",";
        }
        out += "\"" + jsonEscape( arr[ i ] ) + "\"";
    }
    out += "]";
    return out;
}

struct Member
{
    LocalNodeInfo info;
    std::string system_id;
};

std::string encodeMember( const LocalNodeInfo& n, const std::string& system_id )
{
    std::string out = "{";
    out += "\"node_id\":\"" + jsonEscape( n.node_id ) + "\",";
    out += "\"name\":\"" + jsonEscape( n.name ) + "\",";
    out += "\"pid\":" + std::to_string( n.pid ) + ",";
    out += "\"host_id\":\"" + jsonEscape( n.host_id ) + "\",";
    out += "\"system_id\":\"" + jsonEscape( system_id ) + "\",";
    out += "\"ctrl_port\":" + std::to_string( n.ctrl_port ) + ",";
    out += "\"caps\":" + std::to_string( n.caps ) + ",";
    out += "\"publish_topics\":" + encodeStrArray( n.publish_topics ) + ",";
    out += "\"subscribe_topics\":" + encodeStrArray( n.subscribe_topics );
    out += "}";
    return out;
}

bool decodeMember( const JVal& v, Member& out )
{
    if ( v.type != JVal::Obj )
    {
        return false;
    }
    out.info.node_id = getStr( v, "node_id" );
    if ( out.info.node_id.empty() )
    {
        return false;
    }
    out.info.name            = getStr( v, "name" );
    out.info.pid             = getU64( v, "pid" );
    out.info.host_id         = getStr( v, "host_id" );
    out.info.ctrl_port       = static_cast<std::uint16_t>( getU64( v, "ctrl_port" ) );
    out.info.caps            = static_cast<std::uint32_t>( getU64( v, "caps" ) );
    out.info.has_shm         = ( out.info.caps & 1u ) != 0;
    out.info.publish_topics  = getStrArray( v, "publish_topics" );
    out.info.subscribe_topics = getStrArray( v, "subscribe_topics" );
    out.info.last_heartbeat_ms = pal::nowMs();
    out.system_id            = getStr( v, "system_id" );
    return true;
}

std::string encodeMembers( const std::vector<Member>& members )
{
    std::string out = "[";
    for ( std::size_t i = 0; i < members.size(); ++i )
    {
        if ( i != 0 )
        {
            out += ",";
        }
        out += encodeMember( members[ i ].info, members[ i ].system_id );
    }
    out += "]";
    return out;
}

bool decodeMembers( const JVal& obj,
                    std::vector<Member>& out )
{
    const JVal* arr = obj.get( "members" );
    if ( arr == nullptr || arr->type != JVal::Arr )
    {
        return false;
    }
    if ( arr->a.size() > kMaxMember )
    {
        return false;
    }
    out.clear();
    out.reserve( arr->a.size() );
    for ( const auto& item : arr->a )
    {
        Member m;
        if ( decodeMember( item, m ) )
        {
            out.push_back( std::move( m ) );
        }
    }
    return true;
}

std::string encodeRegister( const char* transport,
                            const std::string& segment_name,
                            const std::string& token,
                            const std::string& generation,
                            const LocalNodeInfo& self,
                            const std::string& system_id )
{
    std::string out = "{";
    out += "\"type\":\"REGISTER\",";
    out += std::string( "\"magic\":\"" ) + kMagic + "\",";
    out += "\"version\":" + std::to_string( kProtocolVersion ) + ",";
    out += "\"transport\":\"" + jsonEscape( transport ) + "\",";
    out += "\"segment_name\":\"" + jsonEscape( segment_name ) + "\",";
    out += "\"token\":\"" + jsonEscape( token ) + "\",";
    out += "\"generation_id\":\"" + jsonEscape( generation ) + "\",";
    out += "\"self\":" + encodeMember( self, system_id );
    out += "}";
    return out;
}

std::string encodeSnapshot( const char* type,
                            const std::string& generation,
                            const std::string& segment_name,
                            const char* transport,
                            const std::vector<Member>& members )
{
    std::string out = "{";
    out += std::string( "\"type\":\"" ) + type + "\",";
    out += std::string( "\"magic\":\"" ) + kMagic + "\",";
    out += "\"version\":" + std::to_string( kProtocolVersion ) + ",";
    out += "\"generation_id\":\"" + jsonEscape( generation ) + "\",";
    out += "\"segment_name\":\"" + jsonEscape( segment_name ) + "\",";
    out += "\"transport\":\"" + jsonEscape( transport ) + "\",";
    out += "\"members\":" + encodeMembers( members );
    out += "}";
    return out;
}

// ---- 帧读写 ----
bool sendFrame( int fd, const std::string& json )
{
    if ( json.size() > kMaxFrame )
    {
        return false;
    }
    std::string frame;
    frame.reserve( 4 + json.size() );
    std::uint32_t len = static_cast<std::uint32_t>( json.size() );
    frame.push_back( static_cast<char>( len & 0xff ) );
    frame.push_back( static_cast<char>( ( len >> 8 ) & 0xff ) );
    frame.push_back( static_cast<char>( ( len >> 16 ) & 0xff ) );
    frame.push_back( static_cast<char>( ( len >> 24 ) & 0xff ) );
    frame += json;
    return pal::sendAll( fd, frame.data(), frame.size() );
}

enum class FrameStatus
{
    Got,
    NeedMore,
    TooLarge
};

FrameStatus extractFrame( std::string& acc, std::string& out )
{
    if ( acc.size() < 4 )
    {
        return FrameStatus::NeedMore;
    }
    const unsigned char* p =
        reinterpret_cast<const unsigned char*>( acc.data() );
    const std::uint32_t len = static_cast<std::uint32_t>( p[ 0 ] )
                              | ( static_cast<std::uint32_t>( p[ 1 ] ) << 8 )
                              | ( static_cast<std::uint32_t>( p[ 2 ] ) << 16 )
                              | ( static_cast<std::uint32_t>( p[ 3 ] ) << 24 );
    if ( len == 0 || len > kMaxFrame )
    {
        return FrameStatus::TooLarge;
    }
    if ( acc.size() < 4 + len )
    {
        return FrameStatus::NeedMore;
    }
    out.assign( acc.data() + 4, len );
    acc.erase( 0, 4 + len );
    return FrameStatus::Got;
}

enum class ReadStatus
{
    Got,
    Timeout,
    Closed
};

ReadStatus readFrame( int fd,
                      std::string& acc,
                      std::string& out,
                      int timeout_ms )
{
    for ( ;; )
    {
        FrameStatus fs = extractFrame( acc, out );
        if ( fs == FrameStatus::Got )
        {
            return ReadStatus::Got;
        }
        if ( fs == FrameStatus::TooLarge )
        {
            return ReadStatus::Closed;
        }
        int r = pal::recvSome( fd, acc, timeout_ms );
        if ( r == 0 )
        {
            return ReadStatus::Timeout;
        }
        if ( r < 0 )
        {
            return ReadStatus::Closed;
        }
    }
}

bool isAddrInUse( int err )
{
#if defined( _WIN32 )
    return err == 10048;  // WSAEADDRINUSE
#else
    return err == EADDRINUSE;
#endif
}

#if defined( __linux__ ) || defined( __ANDROID__ )
bool makeAbstractAddr( const std::string& name, sockaddr_un& sa, socklen_t& len )
{
    std::memset( &sa, 0, sizeof( sa ) );
    sa.sun_family = AF_UNIX;
    const std::string full = "yymw_ldb_" + name;
    if ( full.size() + 1 > sizeof( sa.sun_path ) )
    {
        return false;
    }
    std::memcpy( sa.sun_path + 1, full.data(), full.size() );
    len = static_cast<socklen_t>(
        offsetof( sockaddr_un, sun_path ) + 1 + full.size() );
    return true;
}
#endif

}  // namespace

// =============================================================================
// LoopbackDirectory::Impl
// =============================================================================
struct LoopbackDirectory::Impl
{
    Options opts;
    mutable std::mutex m;
    Self self;
    bool self_dirty = true;
    std::string role          = "none";
    bool ready                = false;
    std::string endpoint;
    std::string generation_id;
    std::string reason;
    std::vector<LocalNodeInfo> members;

    std::atomic<bool> stop_ { false };
    std::thread thread_;

    mutable std::mutex fd_m;
    std::vector<int> active_fds;

    ~Impl() { stop(); }

    void trackFd( int fd )
    {
        std::lock_guard<std::mutex> lk( fd_m );
        active_fds.push_back( fd );
    }

    void untrackFd( int fd )
    {
        std::lock_guard<std::mutex> lk( fd_m );
        active_fds.erase(
            std::remove( active_fds.begin(), active_fds.end(), fd ),
            active_fds.end() );
    }

    void wakeFds()
    {
        std::lock_guard<std::mutex> lk( fd_m );
        for ( int fd : active_fds )
        {
            if ( fd >= 0 )
            {
                pal::shutdownFd( fd );
            }
        }
    }

    void setRole( const std::string& next, const std::string& why = {} )
    {
        std::lock_guard<std::mutex> lk( m );
        if ( role != next )
        {
            YYMW_CORE_LOG( 2,
                           "loopback-directory: role %s -> %s endpoint=%s",
                           role.c_str(),
                           next.c_str(),
                           endpoint.c_str() );
            role = next;
        }
        if ( !why.empty() )
        {
            reason = why;
        }
    }

    void setReason( const std::string& why )
    {
        std::lock_guard<std::mutex> lk( m );
        reason = why;
    }

    void setMembers( std::vector<LocalNodeInfo> next )
    {
        std::lock_guard<std::mutex> lk( m );
        members = std::move( next );
    }

    LocalNodeInfo makeSelfInfoLocked() const
    {
        LocalNodeInfo info;
        info.node_id          = self.node_id;
        info.name             = self.name;
        info.pid              = self.pid;
        info.host_id          = self.host_id;
        info.caps             = self.caps;
        info.has_shm          = ( self.caps & 1u ) != 0;
        info.ctrl_port        = self.ctrl_port;
        info.publish_topics   = self.publish_topics;
        info.subscribe_topics = self.subscribe_topics;
        info.last_heartbeat_ms = pal::nowMs();
        return info;
    }

    struct SelfSnap
    {
        LocalNodeInfo info;
        std::string system_id;
        bool dirty = false;
    };

    SelfSnap snapshotSelf()
    {
        std::lock_guard<std::mutex> lk( m );
        SelfSnap s;
        s.info      = makeSelfInfoLocked();
        s.system_id = self.system_id;
        s.dirty     = self_dirty;
        self_dirty  = false;
        return s;
    }

    std::uint16_t derivePort() const
    {
        if ( opts.bootstrap_port != 0 )
        {
            return opts.bootstrap_port;
        }
        std::uint32_t range =
            opts.bootstrap_port_range == 0 ? 1 : opts.bootstrap_port_range;
        std::uint32_t base = opts.bootstrap_port_base;
        std::uint32_t off  = fnv1a32( opts.segment_name ) % range;
        std::uint32_t port = base + off;
        if ( port == 0 || port > 65535 )
        {
            port = 17450 + off % 1000;
        }
        return static_cast<std::uint16_t>( port );
    }

    std::string abstractName() const
    {
        char buf[ 16 ];
        std::snprintf(
            buf, sizeof( buf ), "%08x", fnv1a32( opts.segment_name ) );
        return buf;
    }

    int listenEndpoint( std::uint16_t port,
                        std::uint16_t* actual,
                        int* err_out )
    {
#if defined( __linux__ ) || defined( __ANDROID__ )
        if ( opts.transport == "abstract_uds" )
        {
            int fd = ::socket( AF_UNIX, SOCK_STREAM, 0 );
            if ( fd < 0 )
            {
                if ( err_out )
                {
                    *err_out = errno;
                }
                return -1;
            }
            sockaddr_un sa;
            socklen_t len = 0;
            if ( !makeAbstractAddr( abstractName(), sa, len )
                 || ::bind( fd, (sockaddr*)&sa, len ) != 0
                 || ::listen( fd, 64 ) != 0 )
            {
                if ( err_out )
                {
                    *err_out = errno;
                }
                pal::closeFd( fd );
                return -1;
            }
            if ( actual )
            {
                *actual = port;
            }
            return fd;
        }
#endif
        return pal::tcpListen(
            "127.0.0.1", port, actual, err_out, /*exclusive=*/true );
    }

    int acceptEndpoint( int lfd, int timeout_ms )
    {
#if defined( __linux__ ) || defined( __ANDROID__ )
        if ( opts.transport == "abstract_uds" )
        {
            pollfd p { lfd, POLLIN, 0 };
            if ( ::poll( &p, 1, timeout_ms ) <= 0 )
            {
                return -1;
            }
            int cfd = ::accept( lfd, nullptr, nullptr );
            if ( cfd >= 0 )
            {
                pal::setTcpNodelay( cfd );
            }
            return cfd;
        }
#endif
        std::string ip;
        std::uint16_t port = 0;
        return pal::tcpAccept( lfd, ip, port, timeout_ms );
    }

    int connectEndpoint( std::uint16_t port, int timeout_ms )
    {
#if defined( __linux__ ) || defined( __ANDROID__ )
        if ( opts.transport == "abstract_uds" )
        {
            int fd = ::socket( AF_UNIX, SOCK_STREAM, 0 );
            if ( fd < 0 )
            {
                return -1;
            }
            sockaddr_un sa;
            socklen_t len = 0;
            if ( !makeAbstractAddr( abstractName(), sa, len )
                 || ::connect( fd, (sockaddr*)&sa, len ) != 0 )
            {
                pal::closeFd( fd );
                return -1;
            }
            return fd;
        }
#endif
        return pal::tcpConnect( "127.0.0.1", port, timeout_ms );
    }

    void sleepStop( std::uint32_t ms )
    {
        for ( std::uint32_t s = 0; s < ms && !stop_.load(); s += 20 )
        {
            pal::sleepMs( std::min<std::uint32_t>( 20, ms - s ) );
        }
    }

    // ---- Leader ----
    struct Conn
    {
        int fd = -1;
        std::string acc;
        std::string node_id;
        std::uint64_t last_seen_ms = 0;
    };

    bool validateCommon( const JVal& v, std::string* why )
    {
        if ( getStr( v, "magic" ) != kMagic )
        {
            *why = "magic mismatch";
            return false;
        }
        if ( static_cast<int>( getU64( v, "version" ) ) != kProtocolVersion )
        {
            *why = "version mismatch";
            return false;
        }
        if ( getStr( v, "segment_name" ) != opts.segment_name )
        {
            *why = "segment_name mismatch";
            return false;
        }
        if ( getStr( v, "transport" ) != opts.transport )
        {
            *why = "transport mismatch";
            return false;
        }
        return true;
    }

    void runLeader( int lfd, std::uint16_t actual_port )
    {
        {
            std::lock_guard<std::mutex> lk( m );
            endpoint = std::string( opts.transport == "abstract_uds"
                                        ? "uds/@yymw_ldb_"
                                        : "tcp/127.0.0.1:" )
                       + ( opts.transport == "abstract_uds"
                               ? abstractName()
                               : std::to_string( actual_port ) );
            generation_id = randomJitterHex();
            ready         = true;
            reason.clear();
            role = "leader";
            members.clear();
        }
        YYMW_CORE_LOG( 2,
                       "loopback-directory: elected leader endpoint=%s gen=%s",
                       endpoint.c_str(),
                       generation_id.c_str() );

        std::uint64_t last_broadcast = 0;
        bool dirty                   = true;
        std::vector<Conn> conns;
        const std::uint32_t hb_ms =
            opts.heartbeat_ms == 0 ? 1000 : opts.heartbeat_ms;
        const std::uint32_t dead_ms =
            opts.dead_ms == 0 ? 3000 : opts.dead_ms;

        auto closeConn = [ & ]( std::size_t idx )
        {
            if ( conns[ idx ].fd >= 0 )
            {
                untrackFd( conns[ idx ].fd );
                pal::closeFd( conns[ idx ].fd );
            }
            conns.erase( conns.begin() + static_cast<std::ptrdiff_t>( idx ) );
        };

        std::unordered_map<std::string, Member> member_map;
        auto buildMemberList = [ & ]() -> std::vector<Member>
        {
            const std::uint64_t now = pal::nowMs();
            std::vector<Member> list;
            SelfSnap snap;
            {
                std::lock_guard<std::mutex> lk( m );
                snap.info      = makeSelfInfoLocked();
                snap.system_id = self.system_id;
            }
            list.push_back( Member { snap.info, snap.system_id } );
            for ( auto& kv : member_map )
            {
                if ( kv.first == snap.info.node_id )
                {
                    continue;
                }
                kv.second.info.last_heartbeat_ms = now;
                list.push_back( kv.second );
            }
            return list;
        };
        auto rebuildAndBroadcast = [ & ]( bool force )
        {
            const std::uint64_t now = pal::nowMs();
            if ( !force && !dirty && now - last_broadcast < hb_ms )
            {
                return;
            }
            std::vector<Member> list = buildMemberList();
            const std::string frame =
                encodeSnapshot( "SNAPSHOT",
                                generation_id,
                                opts.segment_name,
                                opts.transport.c_str(),
                                list );
            for ( auto it = conns.begin(); it != conns.end(); )
            {
                if ( it->node_id.empty() )
                {
                    ++it;
                    continue;
                }
                if ( !sendFrame( it->fd, frame ) )
                {
                    YYMW_CORE_LOG( 2,
                                   "loopback-directory: drop follower %s "
                                   "(send snapshot failed)",
                                   it->node_id.c_str() );
                    const std::string nid = it->node_id;
                    untrackFd( it->fd );
                    pal::closeFd( it->fd );
                    it = conns.erase( it );
                    member_map.erase( nid );
                    dirty = true;
                    continue;
                }
                ++it;
            }
            std::vector<LocalNodeInfo> infos;
            infos.reserve( list.size() );
            for ( auto& mm : list )
            {
                infos.push_back( std::move( mm.info ) );
            }
            {
                std::lock_guard<std::mutex> lk( m );
                members = std::move( infos );
            }
            last_broadcast = now;
            dirty          = false;
        };

        while ( !stop_.load() )
        {
            const int cfd = acceptEndpoint( lfd, 20 );
            if ( cfd >= 0 )
            {
                trackFd( cfd );
                Conn c;
                c.fd           = cfd;
                c.last_seen_ms = pal::nowMs();
                conns.push_back( std::move( c ) );
                YYMW_CORE_LOG( 3,
                               "loopback-directory: accepted connection fd=%d",
                               cfd );
            }
            const std::uint64_t now = pal::nowMs();
            for ( std::size_t i = 0; i < conns.size(); )
            {
                if ( conns[ i ].fd < 0 )
                {
                    closeConn( i );
                    continue;
                }
                Conn& c = conns[ i ];
                bool close_it = false;
                for ( int burst = 0; burst < 64; ++burst )
                {
                    std::string json;
                    ReadStatus rs = readFrame( c.fd, c.acc, json, 0 );
                    if ( rs == ReadStatus::Timeout )
                    {
                        break;
                    }
                    if ( rs == ReadStatus::Closed )
                    {
                        close_it = true;
                        break;
                    }
                    JVal v;
                    if ( !parseJson( json, v )
                         || getStr( v, "type" ) != "REGISTER" )
                    {
                        close_it = true;
                        break;
                    }
                    std::string why;
                    if ( !validateCommon( v, &why )
                         || getStr( v, "token" ) != opts.token )
                    {
                        YYMW_CORE_LOG(
                            1,
                            "loopback-directory: reject REGISTER from fd=%d: %s%s",
                            c.fd,
                            why.empty() ? "token mismatch" : why.c_str(),
                            "" );
                        close_it = true;
                        break;
                    }
                    const JVal* sv = v.get( "self" );
                    Member mbr;
                    if ( sv == nullptr || !decodeMember( *sv, mbr ) )
                    {
                        close_it = true;
                        break;
                    }
                    if ( !c.node_id.empty()
                         && c.node_id != mbr.info.node_id )
                    {
                        YYMW_CORE_LOG( 1,
                                       "loopback-directory: reject connection "
                                       "bound to %s sending node_id %s",
                                       c.node_id.c_str(),
                                       mbr.info.node_id.c_str() );
                        close_it = true;
                        break;
                    }
                    // 同 node_id 旧连接（重启/重连残留）先标记关闭，避免
                    // 在遍历中 erase 导致当前连接引用失效
                    for ( std::size_t j = 0; j < conns.size(); ++j )
                    {
                        if ( j != i && conns[ j ].fd >= 0
                             && conns[ j ].node_id == mbr.info.node_id )
                        {
                            untrackFd( conns[ j ].fd );
                            pal::closeFd( conns[ j ].fd );
                            conns[ j ].node_id.clear();
                        }
                    }
                    const bool first_register = c.node_id.empty();
                    c.node_id      = mbr.info.node_id;
                    c.last_seen_ms = now;
                    member_map[ mbr.info.node_id ] = std::move( mbr );
                    dirty = true;
                    if ( first_register )
                    {
                        const std::vector<Member> list = buildMemberList();
                        const std::string welcome =
                            encodeSnapshot( "WELCOME",
                                            generation_id,
                                            opts.segment_name,
                                            opts.transport.c_str(),
                                            list );
                        if ( !sendFrame( c.fd, welcome ) )
                        {
                            close_it = true;
                            break;
                        }
                        std::vector<LocalNodeInfo> infos;
                        infos.reserve( list.size() );
                        for ( auto& mm : list )
                        {
                            infos.push_back( mm.info );
                        }
                        std::lock_guard<std::mutex> lk( m );
                        members = std::move( infos );
                    }
                }
                if ( close_it )
                {
                    if ( !conns[ i ].node_id.empty() )
                    {
                        member_map.erase( conns[ i ].node_id );
                        dirty = true;
                    }
                    closeConn( i );
                    continue;
                }
                if ( now - conns[ i ].last_seen_ms > dead_ms )
                {
                    YYMW_CORE_LOG( 2,
                                   "loopback-directory: follower %s timed out",
                                   conns[ i ].node_id.c_str() );
                    if ( !conns[ i ].node_id.empty() )
                    {
                        member_map.erase( conns[ i ].node_id );
                        dirty = true;
                    }
                    closeConn( i );
                    continue;
                }
                ++i;
            }
            // 收缩事件上限：单个 Follower 重连可能使 vector 变化，安全循环
            if ( conns.size() > kMaxMember )
            {
                for ( std::size_t i = kMaxMember; i < conns.size(); ++i )
                {
                    if ( !conns[ i ].node_id.empty() )
                    {
                        member_map.erase( conns[ i ].node_id );
                    }
                    untrackFd( conns[ i ].fd );
                    pal::closeFd( conns[ i ].fd );
                }
                conns.resize( kMaxMember );
                dirty = true;
            }
            rebuildAndBroadcast( false );
        }

        for ( auto& c : conns )
        {
            untrackFd( c.fd );
            pal::closeFd( c.fd );
        }
        conns.clear();
    }

    // ---- Follower ----
    // 返回值：0 = 会话已建立并结束（需重选）；1 = connect 失败；2 = 握手冲突
    int runFollower( std::uint16_t port )
    {
        int fd = connectEndpoint( port, 1000 );
        if ( fd < 0 )
        {
            return 1;
        }
        trackFd( fd );
        const std::uint32_t hb_ms =
            opts.heartbeat_ms == 0 ? 1000 : opts.heartbeat_ms;
        const std::uint32_t dead_ms =
            opts.dead_ms == 0 ? 3000 : opts.dead_ms;

        SelfSnap snap = snapshotSelf();
        std::string reg = encodeRegister( opts.transport.c_str(),
                                          opts.segment_name,
                                          opts.token,
                                          std::string(),
                                          snap.info,
                                          snap.system_id );
        if ( !sendFrame( fd, reg ) )
        {
            untrackFd( fd );
            pal::closeFd( fd );
            return 1;
        }

        std::string acc;
        std::string json;
        ReadStatus rs = readFrame( fd, acc, json, 1000 );
        if ( rs != ReadStatus::Got )
        {
            setReason( "bootstrap endpoint conflict: no WELCOME (port occupied "
                       "by non-yymw process or handshake rejected)" );
            YYMW_CORE_LOG( 1,
                           "loopback-directory: handshake failed endpoint=%s "
                           "(no WELCOME, port conflict or token/config mismatch)",
                           endpoint.c_str() );
            untrackFd( fd );
            pal::closeFd( fd );
            return 2;
        }
        JVal welcome;
        std::string why;
        if ( !parseJson( json, welcome )
             || getStr( welcome, "type" ) != "WELCOME"
             || !validateCommon( welcome, &why ) )
        {
            setReason( "bootstrap endpoint conflict: "
                       + ( why.empty() ? std::string( "invalid WELCOME" )
                                       : why ) );
            YYMW_CORE_LOG( 1,
                           "loopback-directory: bootstrap endpoint conflict "
                           "endpoint=%s reason=%s",
                           endpoint.c_str(),
                           why.empty() ? "invalid WELCOME" : why.c_str() );
            untrackFd( fd );
            pal::closeFd( fd );
            return 2;
        }
        const std::string gen = getStr( welcome, "generation_id" );
        if ( gen.empty() )
        {
            untrackFd( fd );
            pal::closeFd( fd );
            return 2;
        }
        std::vector<Member> parsed;
        if ( !decodeMembers( welcome, parsed ) )
        {
            untrackFd( fd );
            pal::closeFd( fd );
            return 2;
        }
        {
            std::lock_guard<std::mutex> lk( m );
            generation_id = gen;
            ready         = true;
            reason.clear();
            role = "follower";
            members.clear();
            members.reserve( parsed.size() );
            for ( auto& mm : parsed )
            {
                members.push_back( std::move( mm.info ) );
            }
        }
        YYMW_CORE_LOG( 2,
                       "loopback-directory: joined leader endpoint=%s gen=%s",
                       endpoint.c_str(),
                       gen.c_str() );

        std::uint64_t last_snapshot = pal::nowMs();
        std::uint64_t last_register = 0;
        bool local_dirty            = true;
        while ( !stop_.load() )
        {
            const std::uint64_t now = pal::nowMs();
            SelfSnap cur           = snapshotSelf();
            if ( cur.dirty )
            {
                local_dirty = true;
            }
            if ( local_dirty || now - last_register >= hb_ms )
            {
                const std::string frame =
                    encodeRegister( opts.transport.c_str(),
                                    opts.segment_name,
                                    opts.token,
                                    gen,
                                    cur.info,
                                    cur.system_id );
                if ( !sendFrame( fd, frame ) )
                {
                    break;
                }
                last_register = now;
                local_dirty   = false;
            }
            for ( int burst = 0; burst < 32; ++burst )
            {
                std::string msg;
                ReadStatus r = readFrame( fd, acc, msg, 20 );
                if ( r == ReadStatus::Timeout )
                {
                    break;
                }
                if ( r == ReadStatus::Closed )
                {
                    rs = ReadStatus::Closed;
                    break;
                }
                JVal v;
                if ( !parseJson( msg, v ) )
                {
                    continue;
                }
                if ( getStr( v, "type" ) == "SNAPSHOT"
                     && getStr( v, "generation_id" ) == gen
                     && getStr( v, "magic" ) == kMagic )
                {
                    std::vector<Member> next;
                    if ( decodeMembers( v, next ) )
                    {
                        std::vector<LocalNodeInfo> infos;
                        infos.reserve( next.size() );
                        for ( auto& mm : next )
                        {
                            infos.push_back( std::move( mm.info ) );
                        }
                        {
                            std::lock_guard<std::mutex> lk( m );
                            members = std::move( infos );
                        }
                        last_snapshot = pal::nowMs();
                    }
                }
            }
            if ( rs == ReadStatus::Closed )
            {
                break;
            }
            if ( pal::nowMs() - last_snapshot > dead_ms )
            {
                setReason( "leader timeout" );
                break;
            }
        }
        untrackFd( fd );
        pal::closeFd( fd );
        if ( !stop_.load() )
        {
            std::lock_guard<std::mutex> lk( m );
            role  = "reconnecting";
            ready = false;
            YYMW_CORE_LOG( 2,
                           "loopback-directory: leader lost endpoint=%s",
                           endpoint.c_str() );
        }
        return 0;
    }

    void run()
    {
        const std::uint16_t port = derivePort();
        std::mt19937 rng( static_cast<std::uint32_t>(
            std::random_device {}() ) );
        {
            std::lock_guard<std::mutex> lk( m );
            endpoint = std::string( opts.transport == "abstract_uds"
                                        ? "uds/@yymw_ldb_"
                                        : "tcp/127.0.0.1:" )
                       + ( opts.transport == "abstract_uds"
                               ? abstractName()
                               : std::to_string( port ) );
        }
        std::uint32_t conflict_backoff = 1000;
        bool first                     = true;
        while ( !stop_.load() )
        {
            if ( first )
            {
                first = false;
                // 初始选举轻微抖动，降低多进程同时启动惊群概率
                sleepStop( static_cast<std::uint32_t>( rng() % 40 ) );
                if ( stop_.load() )
                {
                    break;
                }
            }
            int err             = 0;
            std::uint16_t actual = 0;
            int lfd = listenEndpoint( port, &actual, &err );
            if ( lfd >= 0 )
            {
                trackFd( lfd );
                conflict_backoff = 1000;
                runLeader( lfd, actual );
                untrackFd( lfd );
                pal::closeFd( lfd );
                {
                    std::lock_guard<std::mutex> lk( m );
                    ready = false;
                    role  = "none";
                    members.clear();
                    generation_id.clear();
                }
                continue;
            }
            if ( isAddrInUse( err ) )
            {
                const int rc = runFollower( port );
                if ( rc == 0 )
                {
                    // 会话结束（Leader 失联）：保留已建业务连接，抖动后重选
                    {
                        std::lock_guard<std::mutex> lk( m );
                        if ( role == "follower" )
                        {
                            role  = "reconnecting";
                            ready = false;
                        }
                    }
                    sleepStop( 100 + static_cast<std::uint32_t>( rng() % 400 ) );
                    continue;
                }
                if ( rc == 2 )
                {
                    // 端口被非本协议/配置不一致进程占用：明确报错并退避
                    sleepStop( conflict_backoff );
                    conflict_backoff = std::min<std::uint32_t>(
                        conflict_backoff * 2, 5000 );
                    continue;
                }
                // connect 失败：可能是旧 Leader 崩溃端口释放窗口，快速重试
                sleepStop( 50 + static_cast<std::uint32_t>( rng() % 200 ) );
                continue;
            }
            setReason( "bind failed errno=" + std::to_string( err ) );
            setRole( "none" );
            YYMW_CORE_LOG( 0,
                           "loopback-directory: listen endpoint=%s failed "
                           "errno=%d, retry in %u ms",
                           endpoint.c_str(),
                           err,
                           conflict_backoff );
            sleepStop( conflict_backoff );
            conflict_backoff =
                std::min<std::uint32_t>( conflict_backoff * 2, 5000 );
        }
        {
            std::lock_guard<std::mutex> lk( m );
            ready = false;
            role  = "none";
            members.clear();
        }
    }

    void stop()
    {
        if ( !stop_.exchange( true ) )
        {
            wakeFds();
            if ( thread_.joinable() )
            {
                thread_.join();
            }
        }
    }
};

// =============================================================================
// LoopbackDirectory
// =============================================================================
LoopbackDirectory::LoopbackDirectory()
    : impl_( std::make_unique<Impl>() )
{
}

LoopbackDirectory::~LoopbackDirectory()
{
    stop();
}

bool LoopbackDirectory::start( const Options& opt, const Self& self )
{
    if ( impl_->thread_.joinable() )
    {
        return true;
    }
    if ( opt.transport != "tcp" && opt.transport != "abstract_uds" )
    {
        std::lock_guard<std::mutex> lk( impl_->m );
        impl_->reason = "invalid transport '" + opt.transport + "'";
        return false;
    }
#if !defined( __linux__ ) && !defined( __ANDROID__ )
    if ( opt.transport == "abstract_uds" )
    {
        std::lock_guard<std::mutex> lk( impl_->m );
        impl_->reason = "abstract_uds unsupported on this platform";
        return false;
    }
#endif
    impl_->opts = opt;
    {
        std::lock_guard<std::mutex> lk( impl_->m );
        impl_->self       = self;
        impl_->self_dirty = true;
        impl_->role       = "none";
        impl_->ready      = false;
        impl_->reason.clear();
        impl_->members.clear();
    }
    impl_->stop_.store( false );
    impl_->thread_ = std::thread( &Impl::run, impl_.get() );
    return true;
}

void LoopbackDirectory::stop()
{
    if ( impl_ )
    {
        impl_->stop();
    }
}

void LoopbackDirectory::updateTopics( const std::vector<std::string>& pubs,
                                      const std::vector<std::string>& subs )
{
    std::lock_guard<std::mutex> lk( impl_->m );
    impl_->self.publish_topics   = pubs;
    impl_->self.subscribe_topics = subs;
    impl_->self_dirty            = true;
}

bool LoopbackDirectory::ready() const
{
    std::lock_guard<std::mutex> lk( impl_->m );
    return impl_->ready;
}

std::string LoopbackDirectory::role() const
{
    std::lock_guard<std::mutex> lk( impl_->m );
    return impl_->role;
}

std::string LoopbackDirectory::endpoint() const
{
    std::lock_guard<std::mutex> lk( impl_->m );
    return impl_->endpoint;
}

std::string LoopbackDirectory::generation() const
{
    std::lock_guard<std::mutex> lk( impl_->m );
    return impl_->generation_id;
}

std::string LoopbackDirectory::reason() const
{
    std::lock_guard<std::mutex> lk( impl_->m );
    return impl_->reason;
}

std::vector<LocalNodeInfo> LoopbackDirectory::snapshot() const
{
    std::lock_guard<std::mutex> lk( impl_->m );
    return impl_->members;
}

}  // namespace core
}  // namespace yymw
