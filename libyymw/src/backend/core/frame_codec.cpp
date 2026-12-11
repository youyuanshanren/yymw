/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   头部字段（不含 crc，先占位）
 * @file    frame_codec.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "frame_codec.h"

namespace yymw {
namespace core {
namespace {

void putStr( std::string& s, const std::string& v )
{
    putU16le( s, static_cast<std::uint16_t>( v.size() ) );
    s.append( v );
}

bool getStr( const std::string& p, std::size_t& off, std::string& out )
{
    if ( off + 2 > p.size() )
    {
        return false;
    }
    std::uint16_t n = getU16le( p.data() + off );
    off += 2;
    if ( off + n > p.size() )
    {
        return false;
    }
    out.assign( p.data() + off, n );
    off += n;
    return true;
}

void putUuid( std::string& s, const std::string& hex )
{
    Uuid u = Uuid::fromHex( hex );
    s.append( reinterpret_cast<const char*>( u.b.data() ), kUuidSize );
}

std::string getUuid( const char* p )
{
    Uuid u;
    std::memcpy( u.b.data(), p, kUuidSize );
    return u.hex();
}

}  // namespace

std::string encodeFrame( const Frame& f )
{
    std::string out;
    out.reserve( kFrameHeaderSize + f.topic.size() + f.payload.size() );
    // 头部字段（不含 crc，先占位）
    putU16le( out, kFrameMagic );
    out.push_back( static_cast<char>( kFrameVersion ) );
    out.push_back( static_cast<char>( f.type ) );
    out.push_back( static_cast<char>( f.flags ) );
    out.push_back( 0 );  // reserved
    putU16le( out, static_cast<std::uint16_t>( f.topic.size() ) );
    putU32le( out, f.corr_id );
    putU32le( out, static_cast<std::uint32_t>( f.seq & 0xFFFFFFFFull ) );
    putU32le( out, static_cast<std::uint32_t>( f.payload.size() ) );
    // crc 占位
    std::size_t crc_off = out.size();
    putU32le( out, 0 );
    out.append( f.topic );
    out.append( f.payload );
    // 计算 crc（覆盖 topic+payload）并回填
    std::uint32_t crc  = crc32( out.data() + kFrameHeaderSize,
                                f.topic.size() + f.payload.size() );
    out[ crc_off + 0 ] = static_cast<char>( crc & 0xff );
    out[ crc_off + 1 ] = static_cast<char>( ( crc >> 8 ) & 0xff );
    out[ crc_off + 2 ] = static_cast<char>( ( crc >> 16 ) & 0xff );
    out[ crc_off + 3 ] = static_cast<char>( ( crc >> 24 ) & 0xff );
    return out;
}

DecodeStatus decodeFrame( const char* data,
                           std::size_t len,
                           std::size_t max_frame,
                           Frame& out,
                           std::size_t& consumed )
{
    consumed = 0;
    if ( len < kFrameHeaderSize )
    {
        return DecodeStatus::NeedMore;
    }
    if ( getU16le( data ) != kFrameMagic
         || static_cast<std::uint8_t>( data[ 2 ] ) != kFrameVersion )
    {
        return DecodeStatus::Bad;
    }
    std::uint16_t topic_len   = getU16le( data + 6 );
    std::uint32_t corr_id     = getU32le( data + 8 );
    std::uint32_t seq         = getU32le( data + 12 );
    std::uint32_t payload_len = getU32le( data + 16 );
    std::uint32_t crc         = getU32le( data + 20 );
    // 帧长上限校验（DESIGN §13.5 防畸形长度头撑爆内存）
    if ( topic_len > max_frame || payload_len > max_frame
         || static_cast<std::size_t>( topic_len ) + payload_len
                    + kFrameHeaderSize
                > max_frame + kFrameHeaderSize )
    {
        return DecodeStatus::Bad;
    }
    std::size_t total = kFrameHeaderSize + topic_len + payload_len;
    if ( len < total )
    {
        return DecodeStatus::NeedMore;
    }
    if ( crc != crc32( data + kFrameHeaderSize, topic_len + payload_len ) )
    {
        return DecodeStatus::Bad;
    }
    out.type    = static_cast<std::uint8_t>( data[ 3 ] );
    out.flags   = static_cast<std::uint8_t>( data[ 4 ] );
    out.corr_id = corr_id;
    out.seq     = seq;
    out.topic.assign( data + kFrameHeaderSize, topic_len );
    out.payload.assign( data + kFrameHeaderSize + topic_len, payload_len );
    consumed = total;
    return DecodeStatus::Ok;
}

std::string encodeHello( const std::string& name,
                          const std::string& uuid_hex,
                          const std::string& host_id,
                          std::uint32_t caps,
                          const std::string& endpoint,
                          const std::string& udp_endpoint,
                          const std::string& ipc_endpoint,
                          const std::string& system_id )
{
    std::string s;
    putStr( s, name );
    putUuid( s, uuid_hex );
    putStr( s, host_id );
    putU32le( s, caps );
    putStr( s, endpoint );
    putStr( s, udp_endpoint );
    putStr( s, ipc_endpoint );
    // 尾部可选字段：非空才追加，旧对端解码到已知字段即停（DESIGN §18）
    if ( !system_id.empty() )
    {
        putStr( s, system_id );
    }
    return s;
}

bool decodeHello( const std::string& p, HelloInfo& out )
{
    std::size_t off = 0;
    if ( !getStr( p, off, out.name ) )
    {
        return false;
    }
    if ( off + kUuidSize > p.size() )
    {
        return false;
    }
    out.uuid_hex = getUuid( p.data() + off );
    off += kUuidSize;
    if ( !getStr( p, off, out.host_id ) )
    {
        return false;
    }
    if ( off + 4 > p.size() )
    {
        return false;
    }
    out.caps = getU32le( p.data() + off );
    off += 4;
    if ( !getStr( p, off, out.endpoint ) )
    {
        return false;
    }
    // udp_endpoint / ipc_endpoint
    // 为可选尾字段：旧对端可能不携带，缺失时保持空（向后兼容）
    out.udp_endpoint.clear();
    if ( off < p.size() )
    {
        (void)getStr( p, off, out.udp_endpoint );
    }
    out.ipc_endpoint.clear();
    if ( off < p.size() )
    {
        (void)getStr( p, off, out.ipc_endpoint );
    }
    // system_id 为可选尾字段（DESIGN §18）：旧对端不发则保持空
    out.system_id.clear();
    if ( off < p.size() )
    {
        (void)getStr( p, off, out.system_id );
    }
    return true;
}

std::string encodeSub( const std::string& pattern,
                        std::uint8_t reliability,
                        std::uint8_t transports,
                        std::uint8_t priority,
                        std::uint16_t deadline_ms )
{
    std::string s;
    putStr( s, pattern );
    s.push_back( static_cast<char>( reliability ) );
    s.push_back( static_cast<char>( transports ) );
    s.push_back( static_cast<char>( priority ) );
    putU16le( s, deadline_ms );
    return s;
}

bool decodeSub( const std::string& p, SubInfo& out )
{
    std::size_t off = 0;
    if ( !getStr( p, off, out.pattern ) )
    {
        return false;
    }
    if ( off + 5 > p.size() )
    {
        return false;
    }
    out.reliability = static_cast<std::uint8_t>( p[ off ] );
    out.transports  = static_cast<std::uint8_t>( p[ off + 1 ] );
    out.priority    = static_cast<std::uint8_t>( p[ off + 2 ] );
    out.deadline_ms = getU16le( p.data() + off + 3 );
    return true;
}

std::string encodeUnsub( const std::string& pattern )
{
    std::string s;
    putStr( s, pattern );
    return s;
}

bool decodeUnsub( const std::string& p, std::string& pattern )
{
    std::size_t off = 0;
    return getStr( p, off, pattern );
}

std::string encodeDataPayload( const std::string& src_uuid_hex,
                                 const void* data,
                                 std::size_t len )
{
    std::string s;
    putUuid( s, src_uuid_hex );
    s.append( static_cast<const char*>( data ), len );
    return s;
}

bool splitDataPayload( const std::string& p,
                         std::string& src_uuid_hex,
                         std::string& body )
{
    if ( p.size() < kUuidSize )
    {
        return false;
    }
    src_uuid_hex = getUuid( p.data() );
    body.assign( p.data() + kUuidSize, p.size() - kUuidSize );
    return true;
}

std::string encodeShmPayload( const std::string& src_uuid_hex,
                                const void* desc_bytes,
                                std::size_t desc_len )
{
    std::string s;
    putUuid( s, src_uuid_hex );
    s.append( static_cast<const char*>( desc_bytes ), desc_len );
    return s;
}

bool splitShmPayload( const std::string& p,
                        std::string& src_uuid_hex,
                        std::string& desc_bytes )
{
    if ( p.size() < kUuidSize )
    {
        return false;
    }
    src_uuid_hex = getUuid( p.data() );
    desc_bytes.assign( p.data() + kUuidSize, p.size() - kUuidSize );
    return true;
}

std::string encodeRpcReq( const std::string& src_uuid_hex,
                            const std::string& request )
{
    std::string s;
    putUuid( s, src_uuid_hex );
    s.append( request );
    return s;
}

bool splitRpcReq( const std::string& p,
                    std::string& src_uuid_hex,
                    std::string& request )
{
    if ( p.size() < kUuidSize )
    {
        return false;
    }
    src_uuid_hex = getUuid( p.data() );
    request.assign( p.data() + kUuidSize, p.size() - kUuidSize );
    return true;
}

std::string encodeRpcRep( std::uint8_t status, const std::string& reply )
{
    std::string s;
    s.push_back( static_cast<char>( status ) );
    s.append( reply );
    return s;
}

bool parseRpcRep( const std::string& p,
                    std::uint8_t& status,
                    std::string& reply )
{
    if ( p.empty() )
    {
        return false;
    }
    status = static_cast<std::uint8_t>( p[ 0 ] );
    reply.assign( p.data() + 1, p.size() - 1 );
    return true;
}

}  // namespace core
}  // namespace yymw
