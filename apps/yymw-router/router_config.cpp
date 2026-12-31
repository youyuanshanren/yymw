/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw-router 进程配置解析实现
 * @file    router_config.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * - nlohmann::json::parse(..., ignore_comments=true) 负责注释解析；
 * - yypack::JsonDecoder::decode(const yy::json&, T&) 负责结构体映射；
 * - P1 隔离：每个 section / 根字段独立 try/catch，先解码到副本，成功再提交；
 * - 数组 qos_topics 使用全新空容器，避免 yypack resize 导致预置元素渗漏。
 ************************************************************************/

#include "router_config.h"

#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "yy/YJson.h"
#include "yy/yypack_json.h"
#include "yymw/log.h"

// ======================================================================
// 1. 自定义 codec（namespace yypack，供 YY_PACK_JSON 的 C(...) 调用）
// ======================================================================
namespace yypack {

template <class Decoder, class Owner>
bool reliability_decode( Decoder& de,
                         Owner& self,
                         const char* name,
                         ::yymw::Reliability& value,
                         const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    ::yymw::Reliability parsed;
    if ( raw == "reliable" )
    {
        parsed = ::yymw::Reliability::Reliable;
    }
    else if ( raw == "best_effort" || raw == "besteffort" )
    {
        parsed = ::yymw::Reliability::BestEffort;
    }
    else
    {
        return false;  // 非法枚举：保留原值
    }
    value = parsed;
    return true;
}

template <class Encoder, class Owner>
bool reliability_encode( Encoder& en,
                         const Owner& self,
                         const char* name,
                         const ::yymw::Reliability& value,
                         const Extend* ext )
{
    (void)self;
    std::string s = ( value == ::yymw::Reliability::Reliable ) ? "reliable"
                                                               : "best_effort";
    return en.encode( name, s, ext );
}

template <class Decoder, class Owner>
bool topic_reliability_decode( Decoder& de,
                               Owner& self,
                               const char* name,
                               ::yymw::Reliability& value,
                               const Extend* ext )
{
    if ( !reliability_decode( de, self, name, value, ext ) )
    {
        return false;
    }
    self.has_reliability = true;
    return true;
}

template <class Encoder, class Owner>
bool topic_reliability_encode( Encoder& en,
                               const Owner& self,
                               const char* name,
                               const ::yymw::Reliability& value,
                               const Extend* ext )
{
    return reliability_encode( en, self, name, value, ext );
}

template <class Decoder, class Owner>
bool history_decode( Decoder& de,
                     Owner& self,
                     const char* name,
                     ::yymw::HistoryKind& value,
                     const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    ::yymw::HistoryKind parsed;
    if ( raw == "keep_last" || raw == "keeplast" )
    {
        parsed = ::yymw::HistoryKind::KeepLast;
    }
    else if ( raw == "keep_all" || raw == "keepall" )
    {
        parsed = ::yymw::HistoryKind::KeepAll;
    }
    else
    {
        return false;
    }
    value = parsed;
    return true;
}

template <class Encoder, class Owner>
bool history_encode( Encoder& en,
                     const Owner& self,
                     const char* name,
                     const ::yymw::HistoryKind& value,
                     const Extend* ext )
{
    (void)self;
    std::string s = ( value == ::yymw::HistoryKind::KeepAll ) ? "keep_all"
                                                              : "keep_last";
    return en.encode( name, s, ext );
}

template <class Decoder, class Owner>
bool transport_decode( Decoder& de,
                       Owner& self,
                       const char* name,
                       ::yymw::TransportKind& value,
                       const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    ::yymw::TransportKind parsed;
    if ( raw == "tcp" )
    {
        parsed = ::yymw::TransportKind::Tcp;
    }
    else if ( raw == "udp" )
    {
        parsed = ::yymw::TransportKind::Udp;
    }
    else if ( raw == "mcast" || raw == "multicast" )
    {
        parsed = ::yymw::TransportKind::Multicast;
    }
    else if ( raw == "bcast" || raw == "broadcast" )
    {
        parsed = ::yymw::TransportKind::Broadcast;
    }
    else if ( raw == "ipc" )
    {
        parsed = ::yymw::TransportKind::Ipc;
    }
    else if ( raw == "ws" || raw == "websocket" )
    {
        parsed = ::yymw::TransportKind::WebSocket;
    }
    else if ( raw == "shm" )
    {
        parsed = ::yymw::TransportKind::Shm;
    }
    else
    {
        return false;
    }
    value = parsed;
    return true;
}

template <class Encoder, class Owner>
bool transport_encode( Encoder& en,
                       const Owner& self,
                       const char* name,
                       const ::yymw::TransportKind& value,
                       const Extend* ext )
{
    (void)self;
    const char* s = "tcp";
    switch ( value )
    {
        case ::yymw::TransportKind::Tcp :        s = "tcp"; break;
        case ::yymw::TransportKind::Udp :        s = "udp"; break;
        case ::yymw::TransportKind::Multicast :  s = "mcast"; break;
        case ::yymw::TransportKind::Broadcast :  s = "bcast"; break;
        case ::yymw::TransportKind::Ipc :        s = "ipc"; break;
        case ::yymw::TransportKind::WebSocket :  s = "ws"; break;
        case ::yymw::TransportKind::Shm :        s = "shm"; break;
        default :                                s = "tcp"; break;
    }
    std::string out = s;
    return en.encode( name, out, ext );
}

template <class Decoder, class Owner>
bool topic_transport_decode( Decoder& de,
                             Owner& self,
                             const char* name,
                             ::yymw::TransportKind& value,
                             const Extend* ext )
{
    if ( !transport_decode( de, self, name, value, ext ) )
    {
        return false;
    }
    self.has_transport = true;
    return true;
}

template <class Encoder, class Owner>
bool topic_transport_encode( Encoder& en,
                             const Owner& self,
                             const char* name,
                             const ::yymw::TransportKind& value,
                             const Extend* ext )
{
    return transport_encode( en, self, name, value, ext );
}

template <class Decoder, class Owner>
bool shm_mode_decode( Decoder& de,
                      Owner& self,
                      const char* name,
                      ::yymw::ShmMode& value,
                      const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( raw == "auto" )
    {
        value = ::yymw::ShmMode::Auto;
    }
    else if ( raw == "external" )
    {
        value = ::yymw::ShmMode::External;
    }
    else if ( raw == "disabled" )
    {
        value = ::yymw::ShmMode::Disabled;
    }
    else
    {
        return false;
    }
    return true;
}

template <class Encoder, class Owner>
bool shm_mode_encode( Encoder& en,
                      const Owner& self,
                      const char* name,
                      const ::yymw::ShmMode& value,
                      const Extend* ext )
{
    (void)self;
    std::string s = ::yymw::shmModeName( value );
    if ( s == "unknown" )
    {
        s = "auto";
    }
    return en.encode( name, s, ext );
}

template <class Decoder, class Owner>
bool shm_alloc_decode( Decoder& de,
                       Owner& self,
                       const char* name,
                       ::yymw::ShmAllocMode& value,
                       const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( raw == "oneshot" )
    {
        value = ::yymw::ShmAllocMode::OneShot;
    }
    else if ( raw == "pooled" )
    {
        value = ::yymw::ShmAllocMode::Pooled;
    }
    else
    {
        return false;
    }
    return true;
}

template <class Encoder, class Owner>
bool shm_alloc_encode( Encoder& en,
                       const Owner& self,
                       const char* name,
                       const ::yymw::ShmAllocMode& value,
                       const Extend* ext )
{
    (void)self;
    std::string s = ::yymw::shmAllocModeName( value );
    if ( s == "unknown" )
    {
        s = "oneshot";
    }
    return en.encode( name, s, ext );
}

// ---- 受控字符串：非法值告警并按旧契约回退 ----
template <class Decoder, class Owner>
bool discovery_scope_decode( Decoder& de,
                             Owner& self,
                             const char* name,
                             std::string& value,
                             const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( raw == "all" || raw == "local" )
    {
        value = raw;
        return true;
    }
    YYMW_LOG_WARNING( "[config] discovery.scope 非法值 '%s'，已回退 all",
                      raw.c_str() );
    value = "all";
    return true;
}

template <class Encoder, class Owner>
bool discovery_scope_encode( Encoder& en,
                             const Owner& self,
                             const char* name,
                             const std::string& value,
                             const Extend* ext )
{
    (void)self;
    return en.encode( name, value, ext );
}

template <class Decoder, class Owner>
bool relay_fanout_decode( Decoder& de,
                          Owner& self,
                          const char* name,
                          std::string& value,
                          const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( raw == "shm" || raw == "copy" )
    {
        value = raw;
        return true;
    }
    YYMW_LOG_WARNING( "[config] relay.fanout 非法值，已回退 shm" );
    value = "shm";
    return true;
}

template <class Encoder, class Owner>
bool relay_fanout_encode( Encoder& en,
                          const Owner& self,
                          const char* name,
                          const std::string& value,
                          const Extend* ext )
{
    (void)self;
    return en.encode( name, value, ext );
}

template <class Decoder, class Owner>
bool relay_backpressure_decode( Decoder& de,
                                Owner& self,
                                const char* name,
                                std::string& value,
                                const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( raw == "block" || raw == "drop_oldest" || raw == "drop_newest" )
    {
        value = raw;
        return true;
    }
    YYMW_LOG_WARNING( "[config] relay.backpressure 非法值，已回退 drop_oldest" );
    value = "drop_oldest";
    return true;
}

template <class Encoder, class Owner>
bool relay_backpressure_encode( Encoder& en,
                                const Owner& self,
                                const char* name,
                                const std::string& value,
                                const Extend* ext )
{
    (void)self;
    return en.encode( name, value, ext );
}

template <class Decoder, class Owner>
bool inproc_overflow_decode( Decoder& de,
                             Owner& self,
                             const char* name,
                             std::string& value,
                             const Extend* ext )
{
    (void)self;
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( raw == "drop_oldest" || raw == "drop_newest" )
    {
        value = raw;
        return true;
    }
    YYMW_LOG_WARNING( "[config] inproc.overflow 非法值，已回退 drop_oldest" );
    value = "drop_oldest";
    return true;
}

template <class Encoder, class Owner>
bool inproc_overflow_encode( Encoder& en,
                             const Owner& self,
                             const char* name,
                             const std::string& value,
                             const Extend* ext )
{
    (void)self;
    return en.encode( name, value, ext );
}

template <class Decoder, class Owner>
bool log_level_decode( Decoder& de,
                       Owner& self,
                       const char* name,
                       ::yymw::LogLevel& value,
                       const Extend* ext )
{
    std::string raw;
    bool ok = false;
    try
    {
        ok = de.decode( name, raw, ext );
    }
    catch ( ... )
    {
        return false;
    }
    if ( !ok )
    {
        return false;
    }
    ::yymw::LogLevel parsed;
    if ( raw == "none" )
    {
        parsed = ::yymw::LogLevel::None;
    }
    else if ( raw == "fatal" )
    {
        parsed = ::yymw::LogLevel::Fatal;
    }
    else if ( raw == "critical" )
    {
        parsed = ::yymw::LogLevel::Critical;
    }
    else if ( raw == "error" )
    {
        parsed = ::yymw::LogLevel::Error;
    }
    else if ( raw == "warning" )
    {
        parsed = ::yymw::LogLevel::Warning;
    }
    else if ( raw == "notice" )
    {
        parsed = ::yymw::LogLevel::Notice;
    }
    else if ( raw == "info" )
    {
        parsed = ::yymw::LogLevel::Info;
    }
    else if ( raw == "debug" )
    {
        parsed = ::yymw::LogLevel::Debug;
    }
    else if ( raw == "trace" )
    {
        parsed = ::yymw::LogLevel::Trace;
    }
    else
    {
        return false;
    }
    value            = parsed;
    self.has_level   = true;
    return true;
}

template <class Encoder, class Owner>
bool log_level_encode( Encoder& en,
                       const Owner& self,
                       const char* name,
                       const ::yymw::LogLevel& value,
                       const Extend* ext )
{
    (void)self;
    std::string s = "info";
    switch ( value )
    {
        case ::yymw::LogLevel::None :     s = "none"; break;
        case ::yymw::LogLevel::Fatal :    s = "fatal"; break;
        case ::yymw::LogLevel::Critical : s = "critical"; break;
        case ::yymw::LogLevel::Error :    s = "error"; break;
        case ::yymw::LogLevel::Warning :  s = "warning"; break;
        case ::yymw::LogLevel::Notice :   s = "notice"; break;
        case ::yymw::LogLevel::Info :     s = "info"; break;
        case ::yymw::LogLevel::Debug :    s = "debug"; break;
        case ::yymw::LogLevel::Trace :    s = "trace"; break;
    }
    return en.encode( name, s, ext );
}

}  // namespace yypack

// ======================================================================
// 2. YY_PACK_JSON 宏声明（全局命名空间，类型写全限定名）
// ======================================================================
YY_PACK_JSON( ::yymw::ChunkedConfig,
              O( enabled, threshold, chunk_size ) );

YY_PACK_JSON( ::yymw::QnxTypedMemoryConfig,
              O( enabled, device_path ) );

YY_PACK_JSON( ::yymw::ShmConfig,
              C( shm_mode, F( 0 ), mode ),
              O( threshold,
                 segment_size,
                 max_chunk,
                 alignment,
                 fallback_copy,
                 zero_copy_receive,
                 protocols,
                 device,
                 fd_channel,
                 fd_timeout_ms,
                 allow_any_peer_uid,
                 name_prefix,
                 qnx_typed_memory,
                 dedup_window,
                 retire_grace_ms ),
              C( shm_alloc, F( 0 ), alloc_mode ),
              O( pool_slot_size,
                 pool_slot_count,
                 pool_wait_ms,
                 pool_retire_grace_ms ) );

YY_PACK_JSON( ::yymw::DiscoveryConfig,
              O( beacon_ms,
                 lease_ms,
                 host_id,
                 metadata,
                 mcast_group,
                 mcast_port,
                 unicast_peers ),
              C( discovery_scope, F( 0 ), scope ) );

YY_PACK_JSON( ::yymw::NetConfig::LinkMonitorConfig,
              O( enabled, interval_ms ) );

YY_PACK_JSON( ::yymw::NetConfig,
              O( interfaces,
                 enable_udp,
                 connect_retry_ms,
                 keepalive_ms,
                 peer_timeout_ms,
                 link_monitor,
                 rcvbuf_bytes,
                 max_frame_bytes,
                 ipc_mode,
                 ipc_dir,
                 ipc_path,
                 ipc_rcvbuf_bytes,
                 ipc_sndbuf_bytes ) );

YY_PACK_JSON( ::yymw::RegistryFallbackConfig,
              O( transport,
                 bootstrap_port,
                 bootstrap_port_base,
                 bootstrap_port_range,
                 token ) );

YY_PACK_JSON( ::yymw::RegistryConfig,
              O( enabled,
                 segment_name,
                 segment_dir,
                 max_nodes,
                 heartbeat_ms,
                 dead_ms,
                 retry_initial_ms,
                 retry_max_ms,
                 auto_connect,
                 startup_policy,
                 fallback ) );

YY_PACK_JSON( ::yymw::NodeRoleConfig, O( system_id, router ) );

YY_PACK_JSON( ::yymw::RelayConfig,
              O( enabled ),
              C( relay_fanout, F( 0 ), fanout ),
              O( direct_fallback ),
              C( relay_backpressure, F( 0 ), backpressure ),
              O( max_queue_depth ) );

YY_PACK_JSON( ::yymw::RouterConfig,
              O( enabled, advertise, control_services, peers ) );

YY_PACK_JSON( ::yymw::HistoryConfig,
              O( patterns, max_bytes_per_topic, depth, ttl_ms ) );

YY_PACK_JSON( ::yymw::InprocConfig,
              O( enabled, workers, queue_capacity ),
              C( inproc_overflow, F( 0 ), overflow ),
              O( pool_capacity, enable_frame_pool ) );

YY_PACK_JSON( ::yymw::QosConfig,
              C( reliability, F( 0 ), reliability ),
              C( history, F( 0 ), history ),
              O( depth, deadline_ms, lifespan_ms, priority, block_on_full ) );

YY_PACK_JSON( ::yymw::QosTopicRule,
              O( pattern ),
              C( topic_reliability, F( 0 ), reliability ),
              C( topic_transport, F( 0 ), transport ),
              O( transport_endpoint, depth, priority, deadline_ms ) );

YY_PACK_JSON( ::yymw::AclConfig,
              O( allow_nodes,
                 deny_nodes,
                 allow_cidrs,
                 deny_cidrs,
                 allow_topics,
                 deny_topics ) );

YY_PACK_JSON( ::yymw::LogConfig, C( log_level, F( 0 ), level ) );

namespace {

using Json = yy::json;

// ======================================================================
// 3. 旧 schema 规范化
// ======================================================================
bool isStringKey( const Json& obj, const char* key )
{
    return obj.is_object() && obj.contains( key ) && obj[ key ].is_string();
}

void copyStringKey( const Json& src,
                    const char* srcKey,
                    Json& dst,
                    const char* dstKey )
{
    if ( isStringKey( src, srcKey ) )
    {
        dst[ dstKey ] = src[ srcKey ];
    }
}

bool isNonNegativeNumber( const Json& j )
{
    return j.is_number() && j.get<double>() >= 0.0;
}

bool isValidReliability( const Json& j )
{
    if ( !j.is_string() )
    {
        return false;
    }
    const std::string s = j.get<std::string>();
    return s == "reliable" || s == "best_effort" || s == "besteffort";
}

void setLegacyReliability( const Json& value, Json& doc )
{
    if ( !isValidReliability( value ) )
    {
        return;
    }
    if ( !doc.contains( "qos_default" ) || !doc["qos_default"].is_object() )
    {
        doc["qos_default"] = Json::object();
    }
    doc["qos_default"]["reliability"] = value;
}

void setLegacyNetValue( Json& legacyNet, const char* key, const Json& value )
{
    if ( !legacyNet.is_object() )
    {
        legacyNet = Json::object();
    }
    legacyNet[ key ] = value;
}

Json sanitizeDiscovery( Json disc )
{
    if ( disc.is_object() && disc.contains( "enabled" )
         && disc["enabled"].is_boolean() )
    {
        const bool enabled = disc["enabled"].get<bool>();
        if ( !disc.contains( "scope" ) )
        {
            disc["scope"] = enabled ? "all" : "local";
        }
        disc.erase( "enabled" );
    }
    return disc;
}

Json mergeObjectOverlay( const Json& base, const Json& overlay )
{
    if ( !base.is_object() || !overlay.is_object() )
    {
        return overlay;
    }
    Json merged = base;
    for ( auto it = overlay.begin(); it != overlay.end(); ++it )
    {
        merged[ it.key() ] = it.value();
    }
    return merged;
}

void normalizeLegacySchema( const Json& root, Json& doc )
{
    Json legacyNet = Json::object();

    // ---- 旧扁平根键（最低优先级）----
    copyStringKey( root, "uuid", doc, "uuid" );
    copyStringKey( root, "node_name", doc, "node_name" );
    copyStringKey( root, "connect_endpoint", doc, "connect_endpoint" );
    copyStringKey( root, "listen_endpoint", doc, "listen_endpoint" );
    if ( root.contains( "connect_retry_ms" )
         && isNonNegativeNumber( root["connect_retry_ms"] ) )
    {
        setLegacyNetValue( legacyNet,
                           "connect_retry_ms",
                           static_cast<std::uint64_t>(
                               root["connect_retry_ms"].get<double>() ) );
    }
    if ( root.contains( "reliability" ) )
    {
        setLegacyReliability( root["reliability"], doc );
    }

    // ---- 分组 node{}（覆盖旧扁平键）----
    const bool hasNode = root.contains( "node" ) && root["node"].is_object();
    Json node = hasNode ? root["node"] : Json::object();
    if ( hasNode )
    {
        copyStringKey( node, "uuid", doc, "uuid" );
        copyStringKey( node, "name", doc, "node_name" );
        if ( node.contains( "reliability" ) )
        {
            setLegacyReliability( node["reliability"], doc );
        }
    }

    // ---- discovery：discovery{} > node.host_id/metadata > 旧扁平 ----
    const bool hasDisc = root.contains( "discovery" );
    if ( hasDisc && root["discovery"].is_object() )
    {
        Json disc = sanitizeDiscovery( root["discovery"] );
        if ( hasNode )
        {
            if ( isStringKey( node, "host_id" )
                 && ( !disc.contains( "host_id" )
                      || !disc["host_id"].is_string() ) )
            {
                disc["host_id"] = node["host_id"];
            }
            if ( isStringKey( node, "metadata" )
                 && ( !disc.contains( "metadata" )
                      || !disc["metadata"].is_string() ) )
            {
                disc["metadata"] = node["metadata"];
            }
        }
        doc["discovery"] = std::move( disc );
    }
    else if ( hasDisc )
    {
        // 整段非 object：若 node 有值则仍按旧逻辑生效，否则交给 P1 丢弃
        Json disc = Json::object();
        if ( hasNode )
        {
            copyStringKey( node, "host_id", disc, "host_id" );
            copyStringKey( node, "metadata", disc, "metadata" );
        }
        if ( !disc.empty() )
        {
            doc["discovery"] = std::move( disc );
        }
        else
        {
            doc["discovery"] = root["discovery"];
        }
    }
    else if ( hasNode
              && ( isStringKey( node, "host_id" )
                   || isStringKey( node, "metadata" ) ) )
    {
        Json disc = Json::object();
        copyStringKey( node, "host_id", disc, "host_id" );
        copyStringKey( node, "metadata", disc, "metadata" );
        doc["discovery"] = std::move( disc );
    }

    // ---- 分组 transport{}（覆盖旧扁平键）----
    if ( root.contains( "transport" ) && root["transport"].is_object() )
    {
        const Json& tr = root["transport"];
        copyStringKey( tr, "connect_endpoint", doc, "connect_endpoint" );
        copyStringKey( tr, "listen_endpoint", doc, "listen_endpoint" );
        if ( tr.contains( "connect_retry_ms" )
             && isNonNegativeNumber( tr["connect_retry_ms"] ) )
        {
            setLegacyNetValue( legacyNet,
                               "connect_retry_ms",
                               static_cast<std::uint64_t>(
                                   tr["connect_retry_ms"].get<double>() ) );
        }
    }

    // ---- 同名配置段直接透传 ----
    const char* sections[] = { "chunked", "shm",     "net",      "registry",
                               "acl",     "node_role", "relay", "router",
                               "history", "inproc", "log" };
    for ( const char* key : sections )
    {
        const std::string k( key );
        if ( k == "net" )
        {
            if ( root.contains( key ) && root["net"].is_object() )
            {
                Json netDoc = root["net"];
                // 旧 net.tcp_listen 归一化到 Config.listen_endpoint
                if ( isStringKey( netDoc, "tcp_listen" ) )
                {
                    doc["listen_endpoint"] = netDoc["tcp_listen"];
                    netDoc.erase( "tcp_listen" );
                }
                for ( auto it = legacyNet.begin(); it != legacyNet.end(); ++it )
                {
                    if ( !netDoc.contains( it.key() ) )
                    {
                        netDoc[ it.key() ] = it.value();
                    }
                }
                doc["net"] = std::move( netDoc );
            }
            else if ( root.contains( key ) )
            {
                doc["net"] = root[key];
            }
            else if ( !legacyNet.empty() )
            {
                doc["net"] = legacyNet;
            }
            continue;
        }
        if ( root.contains( key ) )
        {
            doc[ key ] = ( k == "discovery" ) ? sanitizeDiscovery( root[key] )
                                              : root[key];
        }
    }

    // ---- qos{default,topics} → qos_default / qos_topics ----
    if ( root.contains( "qos" ) && root["qos"].is_object() )
    {
        const Json& q = root["qos"];
        if ( q.contains( "default" ) )
        {
            Json qd = doc.contains( "qos_default" )
                              && doc["qos_default"].is_object()
                          ? doc["qos_default"]
                          : Json::object();
            const Json& incoming = q["default"];
            if ( incoming.is_object() )
            {
                for ( auto it = incoming.begin(); it != incoming.end(); ++it )
                {
                    qd[ it.key() ] = it.value();
                }
            }
            else
            {
                qd = incoming;
            }
            doc["qos_default"] = std::move( qd );
        }
        if ( q.contains( "topics" ) && q["topics"].is_array() )
        {
            Json topics = Json::array();
            for ( const auto& item : q["topics"] )
            {
                if ( !item.is_object() )
                {
                    continue;  // 旧解析器跳过非 object 数组元素
                }
                Json rule = item;
                if ( rule.contains( "mcast_group" )
                     && rule["mcast_group"].is_string()
                     && ( !rule.contains( "transport_endpoint" )
                          || !rule["transport_endpoint"].is_string() ) )
                {
                    rule["transport_endpoint"] = rule["mcast_group"];
                }
                topics.push_back( std::move( rule ) );
            }
            doc["qos_topics"] = std::move( topics );
        }
    }

    // ---- 新 schema：普通参数在根级，高级参数统一放 advanced{} ----
    if ( root.contains( "advanced" ) && root["advanced"].is_object() )
    {
        const Json& adv = root["advanced"];
        const char* advSections[] = { "chunked",    "discovery", "shm",
                                      "net",        "registry",  "node_role",
                                      "relay",      "router",    "history",
                                      "inproc",     "log",       "qos_default",
                                      "qos_topics", "acl" };
        for ( const char* key : advSections )
        {
            if ( !adv.contains( key ) )
            {
                continue;
            }
            const std::string k( key );
            Json value = adv[ key ];
            if ( k == "discovery" )
            {
                value = sanitizeDiscovery( value );
            }
            if ( k == "net" && value.is_object()
                 && isStringKey( value, "tcp_listen" ) )
            {
                doc["listen_endpoint"] = value["tcp_listen"];
                value.erase( "tcp_listen" );
            }
            if ( doc.contains( k ) && doc[k].is_object()
                 && value.is_object() )
            {
                doc[k] = mergeObjectOverlay( doc[k], value );
            }
            else
            {
                doc[k] = std::move( value );
            }
        }
    }
}

// ======================================================================
// 4. P1 原子解码（副本提交）
// ======================================================================
template <typename T>
bool decodeUnitAtomic( const Json& doc,
                       const char* key,
                       const char* displayKey,
                       T& target,
                       std::vector<std::string>& warnings )
{
    if ( !doc.is_object() || !doc.contains( key ) )
    {
        return true;
    }
    try
    {
        T tmp = target;
        yypack::JsonDecoder decoder;
        decoder.decode( doc.at( key ), tmp );
        target = std::move( tmp );
        return true;
    }
    catch ( const std::exception& e )
    {
        std::string msg = std::string( displayKey != nullptr ? displayKey : key )
                          + ": " + e.what();
        warnings.push_back( msg );
        YYMW_LOG_WARNING( "[config] %s", msg.c_str() );
        return false;
    }
    catch ( ... )
    {
        std::string msg = std::string( displayKey != nullptr ? displayKey : key )
                          + ": unknown decode error";
        warnings.push_back( msg );
        YYMW_LOG_WARNING( "[config] %s", msg.c_str() );
        return false;
    }
}

template <typename T>
bool decodeArrayUnitAtomic( const Json& doc,
                            const char* key,
                            const char* displayKey,
                            T& target,
                            std::vector<std::string>& warnings )
{
    if ( !doc.is_object() || !doc.contains( key ) )
    {
        return true;
    }
    try
    {
        T tmp {};  // 全新空容器：杜绝预置元素字段渗漏
        yypack::JsonDecoder decoder;
        decoder.decode( doc.at( key ), tmp );
        target = std::move( tmp );
        return true;
    }
    catch ( const std::exception& e )
    {
        std::string msg = std::string( displayKey != nullptr ? displayKey : key )
                          + ": " + e.what();
        warnings.push_back( msg );
        YYMW_LOG_WARNING( "[config] %s", msg.c_str() );
        return false;
    }
    catch ( ... )
    {
        std::string msg = std::string( displayKey != nullptr ? displayKey : key )
                          + ": unknown decode error";
        warnings.push_back( msg );
        YYMW_LOG_WARNING( "[config] %s", msg.c_str() );
        return false;
    }
}

}  // namespace

// ======================================================================
// 5. 公开入口
// ======================================================================
bool loadRouterConfigFile( const std::string& path,
                           yymw::Config& cfg,
                           std::string* err )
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
    try
    {
        root = Json::parse( text, nullptr, true, /*ignore_comments=*/true );
    }
    catch ( const std::exception& e )
    {
        if ( err != nullptr )
        {
            *err = std::string( "config: parse failed: " ) + e.what();
        }
        return false;
    }

    if ( !root.is_object() )
    {
        if ( err != nullptr )
        {
            *err = "config: root must be an object";
        }
        return false;
    }

    // ---- schema_version 校验（缺省 1；超限致命）----
    constexpr std::uint32_t kConfigSchemaVersion = 1;
    if ( root.contains( "schema_version" ) )
    {
        const Json& v = root["schema_version"];
        if ( !v.is_number() )
        {
            if ( err != nullptr )
            {
                *err = "config: schema_version must be an integer";
            }
            return false;
        }
        const double d = v.get<double>();
        if ( d < 0.0 || d != std::floor( d ) )
        {
            if ( err != nullptr )
            {
                *err = "config: schema_version must be an integer";
            }
            return false;
        }
        const std::uint32_t version = static_cast<std::uint32_t>( d );
        if ( version > kConfigSchemaVersion )
        {
            if ( err != nullptr )
            {
                *err = "config: schema_version " + std::to_string( version )
                       + " > supported "
                       + std::to_string( kConfigSchemaVersion )
                       + " (please upgrade libyymw)";
            }
            return false;
        }
    }

    Json doc = Json::object();
    normalizeLegacySchema( root, doc );

    std::vector<std::string> warnings;

    // ---- 根级普通参数逐个独立解码 ----
    decodeUnitAtomic( doc, "uuid", nullptr, cfg.uuid, warnings );
    decodeUnitAtomic(
        doc, "connect_endpoint", nullptr, cfg.connect_endpoint, warnings );
    decodeUnitAtomic(
        doc, "listen_endpoint", nullptr, cfg.listen_endpoint, warnings );
    decodeUnitAtomic( doc, "node_name", nullptr, cfg.node_name, warnings );
    decodeUnitAtomic(
        doc, "qos_default", "qos.default", cfg.qos_default, warnings );
    decodeArrayUnitAtomic(
        doc, "qos_topics", "qos.topics", cfg.qos_topics, warnings );
    decodeUnitAtomic( doc, "acl", nullptr, cfg.acl, warnings );
    decodeUnitAtomic( doc, "log", nullptr, cfg.log, warnings );

    // ---- 高级参数段 P1 隔离解码 ----
    decodeUnitAtomic(
        doc, "chunked", nullptr, cfg.advanced.chunked, warnings );
    decodeUnitAtomic( doc, "shm", nullptr, cfg.advanced.shm, warnings );
    decodeUnitAtomic(
        doc, "discovery", nullptr, cfg.advanced.discovery, warnings );
    decodeUnitAtomic( doc, "net", nullptr, cfg.advanced.net, warnings );
    decodeUnitAtomic(
        doc, "registry", nullptr, cfg.advanced.registry, warnings );
    // 注册表启动策略/回退传输枚举校验：非法值回退默认并告警
    if ( cfg.advanced.registry.startup_policy != "retry"
         && cfg.advanced.registry.startup_policy != "strict"
         && cfg.advanced.registry.startup_policy != "fallback" )
    {
        const std::string msg =
            "registry.startup_policy: invalid value '"
            + cfg.advanced.registry.startup_policy + "', fallback to 'retry'";
        warnings.push_back( msg );
        YYMW_LOG_WARNING( "[config] %s", msg.c_str() );
        cfg.advanced.registry.startup_policy = "retry";
    }
    if ( cfg.advanced.registry.fallback.transport != "tcp"
         && cfg.advanced.registry.fallback.transport != "abstract_uds" )
    {
        const std::string msg =
            "registry.fallback.transport: invalid value '"
            + cfg.advanced.registry.fallback.transport + "', fallback to 'tcp'";
        warnings.push_back( msg );
        YYMW_LOG_WARNING( "[config] %s", msg.c_str() );
        cfg.advanced.registry.fallback.transport = "tcp";
    }
    decodeUnitAtomic(
        doc, "node_role", nullptr, cfg.advanced.node_role, warnings );
    decodeUnitAtomic( doc, "relay", nullptr, cfg.advanced.relay, warnings );
    decodeUnitAtomic( doc, "router", nullptr, cfg.advanced.router, warnings );
    decodeUnitAtomic(
        doc, "history", nullptr, cfg.advanced.history, warnings );
    decodeUnitAtomic( doc, "inproc", nullptr, cfg.advanced.inproc, warnings );

    (void)warnings;
    if ( err != nullptr )
    {
        err->clear();
    }
    return true;
}
