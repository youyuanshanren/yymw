/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   beacon magic "YMD" + version +
 * flags。显式小端序列化（禁止裸结构体上线）。
 * @file    discovery_manager.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "discovery_manager.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "common.h"

#include "../../pal/pal_socket.h"
#include "../../pal/pal_time.h"

namespace yymw {
namespace core {
namespace {

// beacon magic "YMD" + version + flags。显式小端序列化（禁止裸结构体上线）。
constexpr std::uint8_t kBeaconMagic[ 3 ] = { 'Y', 'M', 'D' };
constexpr std::uint8_t kBeaconVersion    = 2;
constexpr std::uint8_t kFlagLeave        = 0x01;
constexpr std::uint8_t kFlagTopicsInline = 0x02;
// 主题内联字节预算（UDP 单包安全余量）：超限 → topics_inline=0（仅 digest
// 粗筛）。
constexpr std::size_t kInlineBudget = 1200;

void put_u8( std::string& s, std::uint8_t v )
{
    s.push_back( static_cast<char>( v ) );
}

void put_str( std::string& s, const std::string& v )
{
    put_u16le( s, static_cast<std::uint16_t>( v.size() ) );
    s.append( v );
}

bool is_multicast_group( const std::string& g )
{
    // 224.0.0.0 ~ 239.255.255.255
    int a = 0, b = 0, c = 0, d = 0;
    if ( std::sscanf( g.c_str(), "%d.%d.%d.%d", &a, &b, &c, &d ) != 4 )
    {
        return false;
    }
    return a >= 224 && a <= 239;
}

// FNV-1a 64：排序后主题串的指纹（超限退化为 digest 粗筛用）。
std::uint64_t fnv1a64( const std::string& s )
{
    std::uint64_t h = 14695981039346656037ull;
    for ( char c : s )
    {
        h ^= static_cast<std::uint8_t>( c );
        h *= 1099511628211ull;
    }
    return h;
}

std::uint64_t topics_digest( const std::vector<std::string>& pubs,
                             const std::vector<std::string>& subs )
{
    std::vector<std::string> all = pubs;
    all.insert( all.end(), subs.begin(), subs.end() );
    std::sort( all.begin(), all.end() );
    std::string joined;
    for ( auto& t : all )
    {
        joined += t;
        joined += '\n';
    }
    return fnv1a64( joined );
}

// 估算内联主题的字节开销（str = 2B 长度 + 内容）。
std::size_t topics_inline_bytes( const std::vector<std::string>& pubs,
                                 const std::vector<std::string>& subs )
{
    std::size_t n = 4;  // 两个 count
    for ( auto& t : pubs )
    {
        n += 2 + t.size();
    }
    for ( auto& t : subs )
    {
        n += 2 + t.size();
    }
    return n;
}

}  // namespace

DiscoveryManager::DiscoveryManager( NodeContext& ctx )
    : ctx_( ctx )
{
}

DiscoveryManager::~DiscoveryManager()
{
    stop();
}

void DiscoveryManager::set_self_topics( BeaconTopics topics )
{
    {
        std::lock_guard<std::mutex> lk( topics_m_ );
        std::sort( topics.pubs.begin(), topics.pubs.end() );
        topics.pubs.erase(
            std::unique( topics.pubs.begin(), topics.pubs.end() ),
            topics.pubs.end() );
        std::sort( topics.subs.begin(), topics.subs.end() );
        topics.subs.erase(
            std::unique( topics.subs.begin(), topics.subs.end() ),
            topics.subs.end() );
        topics.version = self_topics_.version + 1;
        self_topics_   = std::move( topics );
    }
    poke();  // 主题变更即时补发一拍（§3.0.1 要点 1）
}

std::string DiscoveryManager::build_self_beacon( bool leave )
{
    BeaconTopics topics;
    {
        std::lock_guard<std::mutex> lk( topics_m_ );
        topics = self_topics_;
    }
    std::string meta;
    {
        std::lock_guard<std::mutex> lk( meta_m_ );
        meta = self_meta_;
    }
    return encode_beacon( ctx_.uuid_hex,
                          ctx_.name,
                          ctx_.host_id,
                          ctx_.tcp_port,
                          ctx_.udp_port,
                          ctx_.caps,
                          meta,
                          leave,
                          topics );
}

std::string DiscoveryManager::encode_beacon( const std::string& uuid_hex,
                                             const std::string& name,
                                             const std::string& host_id,
                                             std::uint16_t ctrl_port,
                                             std::uint16_t udp_port,
                                             std::uint32_t caps,
                                             const std::string& metadata,
                                             bool leave,
                                             const BeaconTopics& topics )
{
    const std::uint64_t digest = topics_digest( topics.pubs, topics.subs );
    const bool inline_ok =
        topics_inline_bytes( topics.pubs, topics.subs ) <= kInlineBudget;

    std::string s;
    s.append( reinterpret_cast<const char*>( kBeaconMagic ), 3 );
    put_u8( s, kBeaconVersion );
    put_u8(
        s,
        static_cast<std::uint8_t>( ( leave ? kFlagLeave : 0 )
                                   | ( inline_ok ? kFlagTopicsInline : 0 ) ) );
    put_str( s, uuid_hex );
    put_str( s, name );
    put_str( s, host_id );
    put_u16le( s, ctrl_port );
    put_u16le( s, udp_port );
    put_u32le( s, caps );
    put_u32le( s, topics.version );
    put_u64le( s, digest );
    if ( inline_ok )
    {
        put_u16le( s, static_cast<std::uint16_t>( topics.pubs.size() ) );
        for ( auto& t : topics.pubs )
        {
            put_str( s, t );
        }
        put_u16le( s, static_cast<std::uint16_t>( topics.subs.size() ) );
        for ( auto& t : topics.subs )
        {
            put_str( s, t );
        }
    }
    put_str( s, metadata );
    return s;
}

bool DiscoveryManager::decode_beacon( const char* data,
                                      std::size_t len,
                                      Beacon& out )
{
    if ( len < 5 || std::memcmp( data, kBeaconMagic, 3 ) != 0 )
    {
        return false;
    }
    std::size_t o = 3;
    if ( static_cast<std::uint8_t>( data[ o ] ) != kBeaconVersion )
    {
        return false;  // 版本不符（v1 旧节点/未来版本）→ 忽略
    }
    o += 1;
    const std::uint8_t flags = static_cast<std::uint8_t>( data[ o ] );
    o += 1;
    out.leave         = ( flags & kFlagLeave ) != 0;
    out.topics_inline = ( flags & kFlagTopicsInline ) != 0;
    auto rd_str       = [ & ]( std::string& dst ) -> bool
    {
        if ( o + 2 > len )
        {
            return false;
        }
        std::uint16_t n = get_u16le( data + o );
        o += 2;
        if ( o + n > len )
        {
            return false;
        }
        dst.assign( data + o, n );
        o += n;
        return true;
    };
    auto rd_str_list = [ & ]( std::vector<std::string>& dst ) -> bool
    {
        if ( o + 2 > len )
        {
            return false;
        }
        std::uint16_t n = get_u16le( data + o );
        o += 2;
        dst.clear();
        dst.reserve( n );
        for ( std::uint16_t i = 0; i < n; ++i )
        {
            std::string t;
            if ( !rd_str( t ) )
            {
                return false;
            }
            dst.push_back( std::move( t ) );
        }
        return true;
    };
    if ( !rd_str( out.uuid_hex ) || !rd_str( out.name )
         || !rd_str( out.host_id ) )
    {
        return false;
    }
    if ( o + 8 > len )
    {
        return false;
    }
    out.ctrl_port = get_u16le( data + o );
    o += 2;
    out.udp_port = get_u16le( data + o );
    o += 2;
    out.caps = get_u32le( data + o );
    o += 4;
    if ( o + 12 > len )
    {
        return false;
    }
    out.topics_version = get_u32le( data + o );
    o += 4;
    out.topic_digest = get_u64le( data + o );
    o += 8;
    if ( out.topics_inline )
    {
        if ( !rd_str_list( out.pub_topics )
             || !rd_str_list( out.sub_patterns ) )
        {
            return false;
        }
    }
    else
    {
        out.pub_topics.clear();
        out.sub_patterns.clear();
    }
    if ( !rd_str( out.metadata ) )
    {
        return false;
    }
    return true;
}

bool DiscoveryManager::start( const DiscoveryOptions& opt )
{
    if ( run_.load() || !opt.enabled )
    {
        return false;
    }
    opt_ = opt;

    const bool mcast  = is_multicast_group( opt_.mcast_group );
    std::uint16_t got = 0;
    int fd            = -1;
    if ( mcast )
    {
        fd = pal::udp_join_multicast(
            opt_.mcast_port, opt_.mcast_group, opt_.iface, &got );
        if ( fd >= 0 && !opt_.iface.empty() )
        {
            pal::udp_set_multicast_out(
                fd, opt_.iface, true );  // 同机测试可见组播回环
        }
        if ( fd < 0 )
        {
            // 组播不可用（无组播路由）→ 退回单播 socket，仅靠 unicast_peers
            // 发现
            fd = pal::udp_open( "0.0.0.0", opt_.mcast_port, true, &got );
        }
    }
    else
    {
        fd = pal::udp_open( "0.0.0.0", opt_.mcast_port, true, &got );
    }
    if ( fd < 0 )
    {
        YYMW_CORE_LOG(
            1, "discovery: socket bind port %u failed", opt_.mcast_port );
        return false;
    }
    pal::set_recv_buffer( fd, 256u << 10 );
    fd_         = fd;
    bound_port_ = got;
    run_.store( true );
    recv_th_ = std::thread( &DiscoveryManager::recv_loop, this );
    send_th_ = std::thread( &DiscoveryManager::send_loop, this );
    return true;
}

void DiscoveryManager::stop()
{
    if ( !run_.exchange( false ) )
    {
        if ( fd_ >= 0 )
        {
            pal::close_fd( fd_ );
        }
        return;
    }
    // 尽力发一条 leave beacon（对端可提前判死）
    std::string bytes = build_self_beacon( true );
    if ( is_multicast_group( opt_.mcast_group ) )
    {
        pal::udp_sendto( fd_,
                         opt_.mcast_group,
                         opt_.mcast_port,
                         bytes.data(),
                         bytes.size() );
    }
    for ( auto& p : opt_.unicast_peers )
    {
        std::size_t c = p.rfind( ':' );
        if ( c == std::string::npos )
        {
            continue;
        }
        std::uint16_t pp = static_cast<std::uint16_t>(
            std::strtol( p.c_str() + c + 1, nullptr, 10 ) );
        pal::udp_sendto(
            fd_, p.substr( 0, c ), pp, bytes.data(), bytes.size() );
    }
    if ( send_th_.joinable() )
    {
        send_th_.join();
    }
    if ( recv_th_.joinable() )
    {
        recv_th_.join();
    }
    if ( fd_ >= 0 )
    {
        pal::close_fd( fd_ );
    }
}

void DiscoveryManager::poke_unicast( const std::string& ip, std::uint16_t port )
{
    if ( fd_ < 0 || ip.empty() || port == 0 )
    {
        return;
    }
    std::string bytes = build_self_beacon( false );
    pal::udp_sendto( fd_, ip, port, bytes.data(), bytes.size() );
}

void DiscoveryManager::send_loop()
{
    const auto tick = opt_.beacon_ms == 0 ? 500u : opt_.beacon_ms;
    // 首拍立即发一次，加速迟加入者互相发现
    for ( ;; )
    {
        if ( !run_.load() )
        {
            break;
        }
        std::string bytes = build_self_beacon( false );
        if ( is_multicast_group( opt_.mcast_group ) )
        {
            // 双向确认：持续发 beacon，不因已发现对端而停（§13.4）
            pal::udp_sendto( fd_,
                             opt_.mcast_group,
                             opt_.mcast_port,
                             bytes.data(),
                             bytes.size() );
        }
        for ( auto& p : opt_.unicast_peers )
        {
            std::size_t c = p.rfind( ':' );
            if ( c == std::string::npos )
            {
                continue;
            }
            std::uint16_t pp = static_cast<std::uint16_t>(
                std::strtol( p.c_str() + c + 1, nullptr, 10 ) );
            pal::udp_sendto(
                fd_, p.substr( 0, c ), pp, bytes.data(), bytes.size() );
        }

        // 租约淘汰：超过 lease_ms 未再见的节点判静默掉线（§9.1）
        const std::uint64_t now = pal::now_ms();
        std::vector<std::string> expired;
        {
            std::lock_guard<std::mutex> lk( tbl_m_ );
            for ( auto& kv : table_ )
            {
                if ( now - kv.second.last_seen_ms > opt_.lease_ms )
                {
                    expired.push_back( kv.first );
                }
            }
            for ( auto& k : expired )
            {
                table_.erase( k );
            }
        }
        if ( on_lost_ )
        {
            for ( auto& k : expired )
            {
                on_lost_( k, "lease_timeout" );
            }
        }

        // 分片睡眠，快速响应 stop 与 poke（主题变更/显式 poke → 立即补发一拍）
        for ( std::uint32_t s = 0; s < tick && run_.load(); s += 20 )
        {
            if ( poke_.exchange( false, std::memory_order_acq_rel ) )
            {
                break;
            }
            pal::sleep_ms( 20 );
        }
    }
}

void DiscoveryManager::recv_loop()
{
    std::vector<char> buf( 2048 );
    while ( run_.load() )
    {
        std::string ip;
        std::uint16_t port = 0;
        int n = pal::udp_recvfrom( fd_, buf.data(), buf.size(), ip, port, 100 );
        if ( n <= 0 )
        {
            continue;  // 超时或错误（错误由 recvfrom 内部处理，这里继续轮询
                       // run_）
        }
        Beacon b;
        if ( !decode_beacon( buf.data(), static_cast<std::size_t>( n ), b ) )
        {
            continue;
        }
        handle_beacon( b, ip, port );
    }
}

void DiscoveryManager::handle_beacon( const Beacon& b,
                                      const std::string& from_ip,
                                      std::uint16_t from_port )
{
    if ( b.uuid_hex.empty() || b.uuid_hex == ctx_.uuid_hex )
    {
        return;  // 忽略自身 beacon
    }
    bool is_new   = false;
    bool is_leave = false;
    DiscoveredNode node;
    {
        std::lock_guard<std::mutex> lk( tbl_m_ );
        auto it = table_.find( b.uuid_hex );
        if ( b.leave )
        {
            if ( it != table_.end() )
            {
                node = it->second;
                table_.erase( it );
                is_leave = true;
            }
        }
        else
        {
            if ( it == table_.end() )
            {
                is_new        = true;
                node          = DiscoveredNode {};
                node.uuid_hex = b.uuid_hex;
            }
            else
            {
                node = it->second;
            }
            node.name           = b.name;
            node.host_id        = b.host_id;
            node.ctrl_port      = b.ctrl_port;
            node.udp_port       = b.udp_port;
            node.caps           = b.caps;
            node.topics_version = b.topics_version;
            node.topic_digest   = b.topic_digest;
            node.pub_topics     = b.pub_topics;
            node.sub_patterns   = b.sub_patterns;
            node.metadata       = b.metadata;
            node.last_seen_ms   = pal::now_ms();
            // 优先记录可达来源 IP（组播包来源即对端网卡地址）
            if ( node.ctrl_ip.empty() || node.ctrl_ip != from_ip )
            {
                node.ctrl_ip = from_ip;
            }
            node.src_port        = from_port;
            table_[ b.uuid_hex ] = node;
        }
    }
    if ( is_leave )
    {
        if ( on_lost_ )
        {
            on_lost_( b.uuid_hex, "leave" );
        }
        return;
    }
    // 无状态匹配入口：每拍通告都回调（主题可能新增，新节点判断不足以覆盖）
    if ( on_announce_ )
    {
        on_announce_( node );
    }
    if ( is_new && on_disc_ )
    {
        on_disc_( node );
    }
}

std::vector<DiscoveredNode> DiscoveryManager::snapshot()
{
    std::vector<DiscoveredNode> out;
    std::lock_guard<std::mutex> lk( tbl_m_ );
    out.reserve( table_.size() );
    for ( auto& kv : table_ )
    {
        if ( kv.first == ctx_.uuid_hex )
        {
            continue;
        }
        out.push_back( kv.second );
    }
    return out;
}

}  // namespace core
}  // namespace yymw
