/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   极简 JSON 值（只服务于配置加载，不追求通用性）
 * @file    config_loader.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/config_loader.h"

#include "yymw/log.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace yymw {
namespace {

// 本库支持的 yymw 标准配置 schema 版本。配置文件里的 schema_version
// 超过它即报错 （提示升级 libyymw）；缺失按 1 处理，保证向后兼容。
constexpr std::uint32_t kConfigSchemaVersion = 1;

/************************************************************************
 * @brief   极简 JSON 值（只服务于配置加载，不追求通用性）
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct Json
{
    enum class Kind
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Kind kind     = Kind::Null;
    bool boolean  = false;
    double number = 0.0;
    std::string str;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> object;

    [[nodiscard]] const Json* get( const std::string& key ) const
    {
        if ( kind != Kind::Object )
        {
            return nullptr;
        }
        for ( const auto& kv : object )
        {
            if ( kv.first == key )
            {
                return &kv.second;
            }
        }
        return nullptr;
    }
};

/************************************************************************
 * @brief   递归下降 JSON 解析器（支持行注释与块注释）
 * **********************************************************************
 * @remarks
 ************************************************************************/
class Parser
{
public:
    Parser( const std::string& text, std::string* err )
        : text_( text )
        , err_( err )
    {
    }

    bool parse( Json& out )
    {
        skipSpace();
        if ( !parseValue( out ) )
        {
            return false;
        }
        skipSpace();
        if ( pos_ != text_.size() )
        {
            return fail( "trailing characters" );
        }
        return true;
    }

private:
    bool fail( const char* what )
    {
        if ( err_ != nullptr )
        {
            std::ostringstream os;
            os << "config: " << what << " at offset " << pos_;
            *err_ = os.str();
        }
        return false;
    }

    void skipSpace()
    {
        while ( pos_ < text_.size() )
        {
            const char c = text_[ pos_ ];
            if ( std::isspace( static_cast<unsigned char>( c ) ) )
            {
                ++pos_;
                continue;
            }
            if ( c == '/' && pos_ + 1 < text_.size() )
            {
                if ( text_[ pos_ + 1 ] == '/' )
                {
                    pos_ += 2;
                    while ( pos_ < text_.size() && text_[ pos_ ] != '\n' )
                    {
                        ++pos_;
                    }
                    continue;
                }
                if ( text_[ pos_ + 1 ] == '*' )
                {
                    pos_ += 2;
                    while ( pos_ + 1 < text_.size()
                            && !( text_[ pos_ ] == '*'
                                  && text_[ pos_ + 1 ] == '/' ) )
                    {
                        ++pos_;
                    }
                    pos_ = pos_ + 1 < text_.size() ? pos_ + 2 : text_.size();
                    continue;
                }
            }
            break;
        }
    }

    bool parseValue( Json& out )
    {
        skipSpace();
        if ( pos_ >= text_.size() )
        {
            return fail( "unexpected end of input" );
        }

        const char c = text_[ pos_ ];
        if ( c == '{' )
        {
            return parseObject( out );
        }
        if ( c == '[' )
        {
            return parseArray( out );
        }
        if ( c == '"' )
        {
            out.kind = Json::Kind::String;
            return parseString( out.str );
        }
        if ( c == 't' || c == 'f' )
        {
            return parseBool( out );
        }
        if ( c == 'n' )
        {
            if ( text_.compare( pos_, 4, "null" ) == 0 )
            {
                pos_ += 4;
                out.kind = Json::Kind::Null;
                return true;
            }
            return fail( "invalid literal" );
        }
        return parseNumber( out );
    }

    bool parseBool( Json& out )
    {
        if ( text_.compare( pos_, 4, "true" ) == 0 )
        {
            pos_ += 4;
            out.kind    = Json::Kind::Bool;
            out.boolean = true;
            return true;
        }
        if ( text_.compare( pos_, 5, "false" ) == 0 )
        {
            pos_ += 5;
            out.kind    = Json::Kind::Bool;
            out.boolean = false;
            return true;
        }
        return fail( "invalid boolean" );
    }

    bool parseNumber( Json& out )
    {
        const char* begin  = text_.c_str() + pos_;
        char* end          = nullptr;
        const double value = std::strtod( begin, &end );
        if ( end == begin )
        {
            return fail( "invalid number" );
        }
        pos_       = static_cast<std::size_t>( end - text_.c_str() );
        out.kind   = Json::Kind::Number;
        out.number = value;
        return true;
    }

    static void appendUtf8( std::string& out, unsigned cp )
    {
        if ( cp <= 0x7F )
        {
            out.push_back( static_cast<char>( cp ) );
        }
        else if ( cp <= 0x7FF )
        {
            out.push_back( static_cast<char>( 0xC0 | ( cp >> 6 ) ) );
            out.push_back( static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
        }
        else
        {
            out.push_back( static_cast<char>( 0xE0 | ( cp >> 12 ) ) );
            out.push_back( static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) ) );
            out.push_back( static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
        }
    }

    bool parseString( std::string& out )
    {
        ++pos_;  // 跳过起始引号
        out.clear();
        while ( pos_ < text_.size() )
        {
            const char c = text_[ pos_++ ];
            if ( c == '"' )
            {
                return true;
            }
            if ( c != '\\' )
            {
                out.push_back( c );
                continue;
            }
            if ( pos_ >= text_.size() )
            {
                break;
            }
            const char esc = text_[ pos_++ ];
            switch ( esc )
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
                    if ( pos_ + 4 > text_.size() )
                    {
                        return fail( "bad \\u escape" );
                    }
                    unsigned cp = 0;
                    for ( int k = 0; k < 4; ++k )
                    {
                        const char h =
                            text_[ pos_ + static_cast<std::size_t>( k ) ];
                        cp <<= 4;
                        if ( h >= '0' && h <= '9' )
                        {
                            cp |= static_cast<unsigned>( h - '0' );
                        }
                        else if ( h >= 'a' && h <= 'f' )
                        {
                            cp |= static_cast<unsigned>( h - 'a' + 10 );
                        }
                        else if ( h >= 'A' && h <= 'F' )
                        {
                            cp |= static_cast<unsigned>( h - 'A' + 10 );
                        }
                        else
                        {
                            return fail( "bad \\u escape" );
                        }
                    }
                    pos_ += 4;
                    appendUtf8( out, cp );
                    break;
                }
                default :
                    return fail( "bad escape" );
            }
        }
        return fail( "unterminated string" );
    }

    bool parseObject( Json& out )
    {
        out.kind = Json::Kind::Object;
        ++pos_;  // '{'
        skipSpace();
        if ( pos_ < text_.size() && text_[ pos_ ] == '}' )
        {
            ++pos_;
            return true;
        }
        while ( pos_ < text_.size() )
        {
            skipSpace();
            if ( pos_ >= text_.size() || text_[ pos_ ] != '"' )
            {
                return fail( "object key expected" );
            }
            std::string key;
            if ( !parseString( key ) )
            {
                return false;
            }
            skipSpace();
            if ( pos_ >= text_.size() || text_[ pos_ ] != ':' )
            {
                return fail( "':' expected" );
            }
            ++pos_;
            Json value;
            if ( !parseValue( value ) )
            {
                return false;
            }
            out.object.emplace_back( std::move( key ), std::move( value ) );

            skipSpace();
            if ( pos_ < text_.size() && text_[ pos_ ] == ',' )
            {
                ++pos_;
                continue;
            }
            if ( pos_ < text_.size() && text_[ pos_ ] == '}' )
            {
                ++pos_;
                return true;
            }
            return fail( "'}' expected" );
        }
        return fail( "unterminated object" );
    }

    bool parseArray( Json& out )
    {
        out.kind = Json::Kind::Array;
        ++pos_;  // '['
        skipSpace();
        if ( pos_ < text_.size() && text_[ pos_ ] == ']' )
        {
            ++pos_;
            return true;
        }
        while ( pos_ < text_.size() )
        {
            Json value;
            if ( !parseValue( value ) )
            {
                return false;
            }
            out.array.push_back( std::move( value ) );

            skipSpace();
            if ( pos_ < text_.size() && text_[ pos_ ] == ',' )
            {
                ++pos_;
                continue;
            }
            if ( pos_ < text_.size() && text_[ pos_ ] == ']' )
            {
                ++pos_;
                return true;
            }
            return fail( "']' expected" );
        }
        return fail( "unterminated array" );
    }

    const std::string& text_;
    std::size_t pos_  = 0;
    std::string* err_ = nullptr;
};

// ----------------------------------------------------------------------
// 字段合并辅助：类型不匹配时忽略，保持配置容错
// ----------------------------------------------------------------------
bool readString( const Json& obj, const char* key, std::string& out )
{
    const Json* v = obj.get( key );
    if ( v == nullptr || v->kind != Json::Kind::String )
    {
        return false;
    }
    out = v->str;
    return true;
}

bool readBool( const Json& obj, const char* key, bool& out )
{
    const Json* v = obj.get( key );
    if ( v == nullptr || v->kind != Json::Kind::Bool )
    {
        return false;
    }
    out = v->boolean;
    return true;
}

bool readSize( const Json& obj, const char* key, std::size_t& out )
{
    const Json* v = obj.get( key );
    if ( v == nullptr || v->kind != Json::Kind::Number || v->number < 0 )
    {
        return false;
    }
    out = static_cast<std::size_t>( v->number );
    return true;
}

bool readU32( const Json& obj, const char* key, std::uint32_t& out )
{
    std::size_t tmp = out;
    if ( !readSize( obj, key, tmp ) )
    {
        return false;
    }
    out = static_cast<std::uint32_t>( tmp );
    return true;
}

bool readU16( const Json& obj, const char* key, std::uint16_t& out )
{
    std::size_t tmp = out;
    if ( !readSize( obj, key, tmp ) )
    {
        return false;
    }
    out = static_cast<std::uint16_t>( tmp );
    return true;
}

bool readU8( const Json& obj, const char* key, std::uint8_t& out )
{
    std::size_t tmp = out;
    if ( !readSize( obj, key, tmp ) || tmp > 255 )
    {
        return false;
    }
    out = static_cast<std::uint8_t>( tmp );
    return true;
}

// 读取字符串数组；键缺失或非数组时返回 false（保留原值）。
bool readStringArray( const Json& obj,
                        const char* key,
                        std::vector<std::string>& out )
{
    const Json* v = obj.get( key );
    if ( v == nullptr || v->kind != Json::Kind::Array )
    {
        return false;
    }
    out.clear();
    for ( const auto& item : v->array )
    {
        if ( item.kind == Json::Kind::String )
        {
            out.push_back( item.str );
        }
    }
    return true;
}

bool parseReliability( const std::string& s, Reliability& out )
{
    if ( s == "reliable" )
    {
        out = Reliability::Reliable;
        return true;
    }
    if ( s == "best_effort" || s == "besteffort" )
    {
        out = Reliability::BestEffort;
        return true;
    }
    return false;
}

bool parseHistory( const std::string& s, HistoryKind& out )
{
    if ( s == "keep_last" || s == "keeplast" )
    {
        out = HistoryKind::KeepLast;
        return true;
    }
    if ( s == "keep_all" || s == "keepall" )
    {
        out = HistoryKind::KeepAll;
        return true;
    }
    return false;
}

bool parseTransport( const std::string& s, TransportKind& out )
{
    if ( s == "tcp" )
    {
        out = TransportKind::Tcp;
    }
    else if ( s == "udp" )
    {
        out = TransportKind::Udp;
    }
    else if ( s == "mcast" || s == "multicast" )
    {
        out = TransportKind::Multicast;
    }
    else if ( s == "bcast" || s == "broadcast" )
    {
        out = TransportKind::Broadcast;
    }
    else if ( s == "ipc" )
    {
        out = TransportKind::Ipc;
    }
    else if ( s == "ws" || s == "websocket" )
    {
        out = TransportKind::WebSocket;
    }
    else if ( s == "shm" )
    {
        out = TransportKind::Shm;
    }
    else
    {
        return false;
    }
    return true;
}

void applyShm( const Json& root, ShmConfig& shm )
{
    const Json* obj = root.get( "shm" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }

    std::string text;
    if ( readString( *obj, "mode", text ) )
    {
        if ( text == "auto" )
        {
            shm.mode = ShmMode::Auto;
        }
        else if ( text == "external" )
        {
            shm.mode = ShmMode::External;
        }
        else if ( text == "disabled" )
        {
            shm.mode = ShmMode::Disabled;
        }
    }

    readSize( *obj, "threshold", shm.threshold );
    readSize( *obj, "segment_size", shm.segment_size );
    readSize( *obj, "max_chunk", shm.max_chunk );
    readSize( *obj, "alignment", shm.alignment );
    readBool( *obj, "fallback_copy", shm.fallback_copy );
    readBool( *obj, "zero_copy_receive", shm.zero_copy_receive );
    readString( *obj, "device", shm.device );
    readString( *obj, "fd_channel", shm.fd_channel );
    readU32( *obj, "fd_timeout_ms", shm.fd_timeout_ms );
    readBool( *obj, "allow_any_peer_uid", shm.allow_any_peer_uid );
    readString( *obj, "name_prefix", shm.name_prefix );
    readSize( *obj, "dedup_window", shm.dedup_window );
    readU32( *obj, "retire_grace_ms", shm.retire_grace_ms );
    readSize( *obj, "pool_slot_size", shm.pool_slot_size );
    readSize( *obj, "pool_slot_count", shm.pool_slot_count );
    readU32( *obj, "pool_wait_ms", shm.pool_wait_ms );
    readU32( *obj, "pool_retire_grace_ms", shm.pool_retire_grace_ms );

    if ( readString( *obj, "alloc_mode", text ) )
    {
        if ( text == "oneshot" )
        {
            shm.alloc_mode = ShmAllocMode::OneShot;
        }
        else if ( text == "pooled" )
        {
            shm.alloc_mode = ShmAllocMode::Pooled;
        }
    }

    if ( const Json* protocols = obj->get( "protocols" );
         protocols != nullptr && protocols->kind == Json::Kind::Array )
    {
        shm.protocols.clear();
        for ( const auto& item : protocols->array )
        {
            if ( item.kind == Json::Kind::String )
            {
                shm.protocols.push_back( item.str );
            }
        }
    }
}

// "discovery": { beacon_ms, lease_ms, host_id, metadata, enabled, mcast_group,
// mcast_port, unicast_peers:[...] }
void applyDiscovery( const Json& root, DiscoveryConfig& d )
{
    const Json* obj = root.get( "discovery" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readString( *obj, "host_id", d.host_id );
    readString( *obj, "metadata", d.metadata );
    readU32( *obj, "beacon_ms", d.beacon_ms );
    readU32( *obj, "lease_ms", d.lease_ms );
    // DESIGN §11.2 discovery 扩展
    readBool( *obj, "enabled", d.enabled );
    readString( *obj, "mcast_group", d.mcast_group );
    readU16( *obj, "mcast_port", d.mcast_port );
    readStringArray( *obj, "unicast_peers", d.unicast_peers );
    // 发现作用域（DESIGN §9.5）：仅允许 "all" / "local"，非法值告警回退 all
    readString( *obj, "scope", d.scope );
    if ( d.scope != "all" && d.scope != "local" )
    {
        YYMW_LOG_WARNING( "[config] discovery.scope 非法值 '%s'，已回退 all",
                          d.scope.c_str() );
        d.scope = "all";
    }
}

void applyChunked( const Json& root, ChunkedConfig& c )
{
    const Json* obj = root.get( "chunked" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readBool( *obj, "enabled", c.enabled );
    readSize( *obj, "threshold", c.threshold );
    readSize( *obj, "chunk_size", c.chunk_size );
}

// "net": { interfaces:[...], tcp_listen, enable_udp, enable_ws,
//          connect_retry_ms, keepalive_ms, peer_timeout_ms, rcvbuf_bytes,
//          max_frame_bytes, ipc_mode, ipc_path }
void applyNet( const Json& root, NetConfig& n )
{
    const Json* obj = root.get( "net" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readStringArray( *obj, "interfaces", n.interfaces );
    readString( *obj, "tcp_listen", n.tcp_listen );
    readBool( *obj, "enable_udp", n.enable_udp );
    readBool( *obj, "enable_ws", n.enable_ws );
    readU32( *obj, "connect_retry_ms", n.connect_retry_ms );
    readU32( *obj, "keepalive_ms", n.keepalive_ms );
    readU32( *obj, "peer_timeout_ms", n.peer_timeout_ms );
    readU32( *obj, "rcvbuf_bytes", n.rcvbuf_bytes );
    readU32( *obj, "max_frame_bytes", n.max_frame_bytes );
    readString( *obj, "ipc_mode", n.ipc_mode );
    readString( *obj, "ipc_path", n.ipc_path );
    readU32( *obj, "ipc_rcvbuf_bytes", n.ipc_rcvbuf_bytes );
    readU32( *obj, "ipc_sndbuf_bytes", n.ipc_sndbuf_bytes );
    // "link_monitor": { enabled, interval_ms }   DESIGN LINK_MONITOR §5
    if ( const Json* lm = obj->get( "link_monitor" );
         lm != nullptr && lm->kind == Json::Kind::Object )
    {
        readBool( *lm, "enabled", n.link_monitor.enabled );
        std::uint32_t interval = 0;
        if ( readU32( *lm, "interval_ms", interval ) )
        {
            n.link_monitor.interval_ms = static_cast<int>( interval );
        }
    }
}

// "registry": { enabled, segment_name, segment_dir, max_nodes, heartbeat_ms,
// dead_ms, retry_initial_ms, retry_max_ms, auto_connect }
void applyRegistry( const Json& root, RegistryConfig& r )
{
    const Json* obj = root.get( "registry" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readBool( *obj, "enabled", r.enabled );
    readString( *obj, "segment_name", r.segment_name );
    readString( *obj, "segment_dir", r.segment_dir );
    readU32( *obj, "max_nodes", r.max_nodes );
    readU32( *obj, "heartbeat_ms", r.heartbeat_ms );
    readU32( *obj, "dead_ms", r.dead_ms );
    readU32( *obj, "retry_initial_ms", r.retry_initial_ms );
    readU32( *obj, "retry_max_ms", r.retry_max_ms );
    readBool( *obj, "auto_connect", r.auto_connect );
}

// "qos": { default: {...}, topics: [ {...}, ... ] }   DESIGN §5.5 / §11.2
void applyQos( const Json& root,
                QosConfig& def,
                std::vector<QosTopicRule>& topics )
{
    const Json* obj = root.get( "qos" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    std::string text;
    if ( const Json* d = obj->get( "default" );
         d != nullptr && d->kind == Json::Kind::Object )
    {
        if ( readString( *d, "reliability", text ) )
        {
            parseReliability( text, def.reliability );
        }
        if ( readString( *d, "history", text ) )
        {
            parseHistory( text, def.history );
        }
        readU32( *d, "depth", def.depth );
        readU32( *d, "deadline_ms", def.deadline_ms );
        readU32( *d, "lifespan_ms", def.lifespan_ms );
        readU8( *d, "priority", def.priority );
        readBool( *d, "block_on_full", def.block_on_full );
    }
    if ( const Json* arr = obj->get( "topics" );
         arr != nullptr && arr->kind == Json::Kind::Array )
    {
        topics.clear();
        for ( const auto& item : arr->array )
        {
            if ( item.kind != Json::Kind::Object )
            {
                continue;
            }
            QosTopicRule rule;
            readString( item, "pattern", rule.pattern );
            if ( readString( item, "reliability", text ) )
            {
                if ( parseReliability( text, rule.reliability ) )
                {
                    rule.has_reliability = true;
                }
            }
            if ( readString( item, "transport", text ) )
            {
                if ( parseTransport( text, rule.transport ) )
                {
                    rule.has_transport = true;
                }
            }
            // mcast 组播组地址复用为 transport_endpoint（DESIGN 示例
            // mcast_group）
            readString( item, "mcast_group", rule.transport_endpoint );
            readString( item, "transport_endpoint", rule.transport_endpoint );
            readU32( item, "depth", rule.depth );
            readU32( item, "deadline_ms", rule.deadline_ms );
            readU8( item, "priority", rule.priority );
            topics.push_back( std::move( rule ) );
        }
    }
}

// "acl": { allow_nodes, deny_nodes, allow_cidrs, deny_cidrs, allow_topics,
// deny_topics }
void applyAcl( const Json& root, AclConfig& a )
{
    const Json* obj = root.get( "acl" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readStringArray( *obj, "allow_nodes", a.allow_nodes );
    readStringArray( *obj, "deny_nodes", a.deny_nodes );
    readStringArray( *obj, "allow_cidrs", a.allow_cidrs );
    readStringArray( *obj, "deny_cidrs", a.deny_cidrs );
    readStringArray( *obj, "allow_topics", a.allow_topics );
    readStringArray( *obj, "deny_topics", a.deny_topics );
}

// "node_role": { system_id, router }   DESIGN §18 / §11.2
void applyNodeRole( const Json& root, NodeRoleConfig& r )
{
    const Json* obj = root.get( "node_role" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readString( *obj, "system_id", r.system_id );
    readBool( *obj, "router", r.router );
}

// "relay": { enabled, fanout, direct_fallback, backpressure, max_queue_depth }
// DESIGN §18.3
void applyRelay( const Json& root, RelayConfig& r )
{
    const Json* obj = root.get( "relay" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readBool( *obj, "enabled", r.enabled );
    std::string fanout;
    if ( readString( *obj, "fanout", fanout ) )
    {
        if ( fanout != "shm" && fanout != "copy" )
        {
            fanout = "shm";
            YYMW_LOG_WARNING( "[config] relay.fanout 非法值，已回退 shm" );
        }
        r.fanout = fanout;
    }
    readBool( *obj, "direct_fallback", r.direct_fallback );
    std::string bp;
    if ( readString( *obj, "backpressure", bp ) )
    {
        if ( bp != "block" && bp != "drop_oldest" && bp != "drop_newest" )
        {
            bp = "drop_oldest";
            YYMW_LOG_WARNING( "[config] relay.backpressure 非法值，已回退 drop_oldest" );
        }
        r.backpressure = bp;
    }
    readU32( *obj, "max_queue_depth", r.max_queue_depth );
}

// "router": { enabled, priority, advertise, control_services, peers:[...] }
// DESIGN §18
void applyRouter( const Json& root, RouterConfig& r )
{
    const Json* obj = root.get( "router" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readBool( *obj, "enabled", r.enabled );
    std::uint32_t pri = 0;
    if ( readU32( *obj, "priority", pri ) )
    {
        r.priority = static_cast<int>( pri );
    }
    readBool( *obj, "advertise", r.advertise );
    readBool( *obj, "control_services", r.control_services );
    // router 静态互联对端（DESIGN §18.7 链式拓扑）：持久重连，不依赖 beacon
    readStringArray( *obj, "peers", r.peers );
}

// "history": { patterns:[...], max_bytes_per_topic, depth, ttl_ms }
// DESIGN §18.4
void applyHistory( const Json& root, HistoryConfig& h )
{
    const Json* obj = root.get( "history" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readStringArray( *obj, "patterns", h.patterns );
    readSize( *obj, "max_bytes_per_topic", h.max_bytes_per_topic );
    readU32( *obj, "depth", h.depth );
    readU32( *obj, "ttl_ms", h.ttl_ms );
}

// "inproc": { enabled, workers, queue_capacity, overflow, pool_capacity, enable_frame_pool }
// INPROC_TYPED_DESIGN §4.1 / §6.1
void applyInproc( const Json& root, InprocConfig& p )
{
    const Json* obj = root.get( "inproc" );
    if ( obj == nullptr || obj->kind != Json::Kind::Object )
    {
        return;
    }
    readBool( *obj, "enabled", p.enabled );
    readSize( *obj, "workers", p.workers );
    readSize( *obj, "queue_capacity", p.queue_capacity );
    if ( readString( *obj, "overflow", p.overflow ) )
    {
        if ( p.overflow != "drop_oldest" && p.overflow != "drop_newest" )
        {
            YYMW_LOG_WARNING( "[config] inproc.overflow 非法值，已回退 drop_oldest" );
            p.overflow = "drop_oldest";
        }
    }
    readSize( *obj, "pool_capacity", p.pool_capacity );
    readBool( *obj, "enable_frame_pool", p.enable_frame_pool );
}

bool applyRoot( const Json& root, Config& cfg, std::string* err )
{
    if ( root.kind != Json::Kind::Object )
    {
        if ( err != nullptr )
        {
            *err = "config: root must be an object";
        }
        return false;
    }

    // ---- schema 版本 ----
    // 缺失视为 1（兼容既有配置）；超过本库支持上限直接报错，提示升级 libyymw，
    // 避免新配置在旧库上被静默按旧语义解析而走错路径。
    std::uint32_t version = 1;
    if ( root.get( "schema_version" ) != nullptr
         && !readU32( root, "schema_version", version ) )
    {
        if ( err != nullptr )
        {
            *err = "config: schema_version must be an integer";
        }
        return false;
    }
    if ( version > kConfigSchemaVersion )
    {
        if ( err != nullptr )
        {
            *err = "config: schema_version " + std::to_string( version )
                   + " > supported " + std::to_string( kConfigSchemaVersion )
                   + " (please upgrade libyymw)";
        }
        return false;
    }

    // 传输后端由编译期决定（CMake: YYMW_TRANSPORT=core），配置文件不含
    // backend。旧配置若残留 "backend" 键，忽略即可——不报错、不影响行为。

    std::string text;
    readString( root, "config_file", cfg.config_file );

    // ---- 先读旧扁平键（最低优先级，保证向后兼容）----
    readString( root, "uuid", cfg.uuid );
    readString( root, "connect_endpoint", cfg.connect_endpoint );
    readString( root, "listen_endpoint", cfg.listen_endpoint );
    readString( root, "multicast_interface", cfg.multicast_interface );
    readString( root, "rpc_listen_endpoint", cfg.rpc_listen_endpoint );
    readString( root, "rpc_connect_endpoint", cfg.rpc_connect_endpoint );
    readU32( root, "connect_retry_ms", cfg.connect_retry_ms );
    if ( readString( root, "reliability", text ) )
    {
        if ( text == "reliable" )
        {
            cfg.reliability = Reliability::Reliable;
        }
        else if ( text == "best_effort" || text == "besteffort" )
        {
            cfg.reliability = Reliability::BestEffort;
        }
    }

    // ---- 再读标准分组 node{} / transport{}（存在则覆盖，为新的推荐格式）----
    if ( const Json* node = root.get( "node" );
         node != nullptr && node->kind == Json::Kind::Object )
    {
        readString( *node, "uuid", cfg.uuid );
        readString( *node, "name", cfg.node_name );
        readString( *node, "host_id", cfg.discovery.host_id );
        readString( *node, "metadata", cfg.discovery.metadata );
        if ( readString( *node, "reliability", text ) )
        {
            if ( text == "reliable" )
            {
                cfg.reliability = Reliability::Reliable;
            }
            else if ( text == "best_effort" || text == "besteffort" )
            {
                cfg.reliability = Reliability::BestEffort;
            }
        }
    }

    if ( const Json* tr = root.get( "transport" );
         tr != nullptr && tr->kind == Json::Kind::Object )
    {
        readString( *tr, "connect_endpoint", cfg.connect_endpoint );
        readString( *tr, "listen_endpoint", cfg.listen_endpoint );
        readString( *tr, "multicast_interface", cfg.multicast_interface );
        readU32( *tr, "connect_retry_ms", cfg.connect_retry_ms );

        // rpc：标准放 transport.rpc{}；同时兼容 transport 下的扁平
        // rpc_*_endpoint
        if ( const Json* rpc = tr->get( "rpc" );
             rpc != nullptr && rpc->kind == Json::Kind::Object )
        {
            readString( *rpc, "listen_endpoint", cfg.rpc_listen_endpoint );
            readString( *rpc, "connect_endpoint", cfg.rpc_connect_endpoint );
        }
        else
        {
            readString( *tr, "rpc_listen_endpoint", cfg.rpc_listen_endpoint );
            readString(
                *tr, "rpc_connect_endpoint", cfg.rpc_connect_endpoint );
        }
    }

    applyShm( root, cfg.shm );
    applyChunked( root, cfg.chunked );
    applyDiscovery( root, cfg.discovery );
    applyNet( root, cfg.net );
    applyRegistry( root, cfg.registry );
    applyQos( root, cfg.qos_default, cfg.qos_topics );
    applyAcl( root, cfg.acl );
    applyNodeRole( root, cfg.node_role );
    applyRelay( root, cfg.relay );
    applyRouter( root, cfg.router );
    applyHistory( root, cfg.history );
    applyInproc( root, cfg.inproc );
    return true;
}

}  // namespace

bool loadConfigFile( const std::string& path, Config& out, std::string* err )
{
    std::ifstream in( path );
    if ( !in )
    {
        if ( err != nullptr )
        {
            *err = "config: cannot open '" + path + "'";
        }
        return false;
    }

    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();

    Json root;
    std::string parse_err;
    Parser parser( text, &parse_err );
    if ( !parser.parse( root ) )
    {
        if ( err != nullptr )
        {
            *err = parse_err.empty() ? "config: parse failed" : parse_err;
        }
        return false;
    }

    return applyRoot( root, out, err );
}

}  // namespace yymw
