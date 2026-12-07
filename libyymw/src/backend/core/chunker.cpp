/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   DatagramSplitter
 * @file    chunker.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "chunker.h"

#include <algorithm>

#include "common.h"

#include "../../pal/pal_time.h"

namespace yymw {
namespace core {

// ---------------------------------------------------------------------------
// DatagramSplitter
// ---------------------------------------------------------------------------
std::vector<std::string> DatagramSplitter::split(
    const std::string& src_uuid_hex,
    const std::string& frame_bytes )
{
    std::vector<std::string> out;
    if ( frame_bytes.empty() )
    {
        return out;
    }

    Uuid src                      = Uuid::from_hex( src_uuid_hex );
    const std::size_t max_payload = max_datagram_ - kDgramHeaderSize;
    if ( max_payload == 0 )
    {
        return out;
    }

    const std::size_t total = frame_bytes.size();
    // count 是 u16：单帧最多 65535
    // 块；超限时不发送（上层应改用可靠/共享内存通道）
    const std::size_t count = ( total + max_payload - 1 ) / max_payload;
    if ( count == 0 || count > 0xFFFF )
    {
        return out;
    }

    const std::uint32_t frame_id = next_frame_id_++;
    if ( next_frame_id_ == 0 )
    {
        next_frame_id_ = 1;  // 回绕时跳过 0，避免与初始歧义
    }
    const std::uint16_t n16 = static_cast<std::uint16_t>( count );

    out.reserve( count );
    for ( std::size_t i = 0; i < count; ++i )
    {
        const std::size_t off = i * max_payload;
        const std::size_t len = std::min( max_payload, total - off );

        std::string d;
        d.reserve( kDgramHeaderSize + len );
        put_u16le( d, kDgramMagic );
        d.push_back( static_cast<char>( kDgramVersion ) );
        d.append( reinterpret_cast<const char*>( src.b.data() ), 16 );
        put_u32le( d, frame_id );
        put_u16le( d, static_cast<std::uint16_t>( i ) );
        put_u16le( d, n16 );
        put_u32le( d, static_cast<std::uint32_t>( len ) );
        put_u32le( d, crc32( frame_bytes.data() + off, len ) );
        d.append( frame_bytes.data() + off, len );
        out.push_back( std::move( d ) );
    }
    return out;
}

// ---------------------------------------------------------------------------
// DatagramReassembler
// ---------------------------------------------------------------------------
void DatagramReassembler::drop_partial(
    const Key& k,
    std::unordered_map<Key, Partial, KeyHash>::iterator it )
{
    if ( it == inflight_.end() )
    {
        return;
    }
    if ( buffered_bytes_ >= it->second.total_len )
    {
        buffered_bytes_ -= it->second.total_len;
    }
    else
    {
        buffered_bytes_ = 0;
    }
    inflight_.erase( it );
    (void)k;
    ++dropped_frames_;
}

int DatagramReassembler::feed( const char* data,
                               std::size_t len,
                               std::string& out )
{
    out.clear();
    if ( len < kDgramHeaderSize )
    {
        ++malformed_;
        return -1;
    }
    if ( get_u16le( data ) != kDgramMagic
         || static_cast<std::uint8_t>( data[ 2 ] ) != kDgramVersion )
    {
        ++malformed_;
        return -1;
    }

    Uuid src {};
    std::copy( data + 3, data + 19, reinterpret_cast<char*>( src.b.data() ) );
    const std::uint32_t frame_id    = get_u32le( data + 19 );
    const std::uint16_t index       = get_u16le( data + 23 );
    const std::uint16_t count       = get_u16le( data + 25 );
    const std::uint32_t payload_len = get_u32le( data + 27 );
    const std::uint32_t crc         = get_u32le( data + 31 );

    if ( count == 0 || index >= count || payload_len > 0xFFFFu )
    {
        ++malformed_;
        return -1;
    }
    if ( count > opt_.max_chunks )
    {
        // 防恶意/超限头：整帧视为非法
        ++malformed_;
        return -1;
    }
    if ( len < kDgramHeaderSize + payload_len )
    {
        ++malformed_;  // 数据报被截断
        return -1;
    }
    const char* payload = data + kDgramHeaderSize;
    if ( crc32( payload, payload_len ) != crc )
    {
        ++malformed_;  // 校验失败
        return -1;
    }

    purge_expired();

    const std::string src_hex = src.hex();
    last_src_ = src_hex;  // 合法头：记录发送者身份供上层映射 node_id
    Key k { src_hex, frame_id };
    auto it                 = inflight_.find( k );
    const std::uint64_t now = pal::now_ms();

    if ( it == inflight_.end() )
    {
        // 在途帧数上限：淘汰最久未收到块的半帧
        if ( inflight_.size() >= opt_.max_inflight )
        {
            auto oldest = inflight_.begin();
            for ( auto i2 = inflight_.begin(); i2 != inflight_.end(); ++i2 )
            {
                if ( i2->second.last_ms < oldest->second.last_ms )
                {
                    oldest = i2;
                }
            }
            drop_partial( oldest->first, oldest );
        }
        Partial p;
        p.count = count;
        p.parts.resize( count );
        p.got.assign( count, false );
        p.first_ms = now;
        p.last_ms  = now;
        it         = inflight_.emplace( k, std::move( p ) ).first;
    }
    else if ( it->second.count != count )
    {
        // 同一 (src, frame_id) 出现不一致 count：视为伪造/串号，丢弃
        drop_partial( k, it );
        ++malformed_;
        return -1;
    }

    Partial& part = it->second;
    if ( part.got[ index ] )
    {
        ++duplicate_chunks_;  // 重复块，忽略
        return 0;
    }

    // 内存上限保护：超预算则丢弃当前半帧（整帧作废）
    if ( buffered_bytes_ + payload_len > opt_.max_bytes )
    {
        drop_partial( k, it );
        return -1;
    }

    part.parts[ index ].assign( payload, payload_len );
    part.got[ index ] = true;
    part.received += 1;
    part.total_len += payload_len;
    part.last_ms = now;
    buffered_bytes_ += payload_len;

    if ( part.received < static_cast<std::uint32_t>( count ) )
    {
        return 0;  // 需更多块
    }

    // 收齐：按 index 顺序拼接
    out.reserve( part.total_len );
    for ( std::uint16_t i = 0; i < count; ++i )
    {
        out.append( part.parts[ i ] );
    }
    buffered_bytes_ -= part.total_len;
    if ( buffered_bytes_ > opt_.max_bytes )
    {
        buffered_bytes_ = 0;  // 记账兜底
    }
    inflight_.erase( it );
    ++reassembled_;
    return 1;
}

void DatagramReassembler::purge_expired()
{
    const std::uint64_t now = pal::now_ms();
    for ( auto it = inflight_.begin(); it != inflight_.end(); )
    {
        if ( now >= it->second.last_ms
             && ( now - it->second.last_ms ) > opt_.timeout_ms )
        {
            auto to_drop = it++;
            drop_partial( to_drop->first, to_drop );
        }
        else
        {
            ++it;
        }
    }
}

}  // namespace core
}  // namespace yymw
