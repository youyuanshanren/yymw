/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   atomic 成员不可默认移动：逐字段重建
 * @file    publisher.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/publisher.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "yymw/backend.h"
#include "yymw/chunk_reassembler.h"

namespace yymw {

Publisher::Publisher( std::unique_ptr<IPublisherBackend> backend,
                      const ChunkedConfig& chunked )
    : impl_( std::move( backend ) )
    , chunked_enabled_( chunked.enabled )
    , chunked_threshold_( chunked.threshold )
    , chunk_size_( chunked.chunk_size > 0 ? chunked.chunk_size : 1400 )
{
}

Publisher::~Publisher() = default;

// atomic 成员不可默认移动：逐字段重建
Publisher::Publisher( Publisher&& other ) noexcept
    : impl_( std::move( other.impl_ ) )
    , chunked_enabled_( other.chunked_enabled_ )
    , chunked_threshold_( other.chunked_threshold_ )
    , chunk_size_( other.chunk_size_ )
    , chunked_frame_id_(
          other.chunked_frame_id_.load( std::memory_order_relaxed ) )
    , chunked_frames_( other.chunked_frames_.load( std::memory_order_relaxed ) )
    , chunked_chunks_( other.chunked_chunks_.load( std::memory_order_relaxed ) )
    , chunked_failures_(
          other.chunked_failures_.load( std::memory_order_relaxed ) )
{
}

Publisher& Publisher::operator=( Publisher&& other ) noexcept
{
    if ( this != &other )
    {
        impl_              = std::move( other.impl_ );
        chunked_enabled_   = other.chunked_enabled_;
        chunked_threshold_ = other.chunked_threshold_;
        chunk_size_        = other.chunk_size_;
        chunked_frame_id_.store(
            other.chunked_frame_id_.load( std::memory_order_relaxed ),
            std::memory_order_relaxed );
        chunked_frames_.store(
            other.chunked_frames_.load( std::memory_order_relaxed ),
            std::memory_order_relaxed );
        chunked_chunks_.store(
            other.chunked_chunks_.load( std::memory_order_relaxed ),
            std::memory_order_relaxed );
        chunked_failures_.store(
            other.chunked_failures_.load( std::memory_order_relaxed ),
            std::memory_order_relaxed );
    }
    return *this;
}

bool Publisher::publish( const void* data, std::size_t size )
{
    if ( !impl_ )
    {
        return false;
    }

    // 自动分块：拷贝路径大消息可靠化。zenoh-pico 的 Z_BATCH_UNICAST_SIZE=2048
    // 使单条大 put 静默丢失；切成远小于 batch 的块后每块一条普通 put，
    // 接收端 Subscriber 自动重组。已带分块头的消息不再二次分块。
    if ( chunked_enabled_ && size > chunked_threshold_
         && !chunked::isChunkHeader( data, size ) )
    {
        return publishChunked( data, size );
    }
    return impl_->publish( data, size );
}

bool Publisher::publish( const std::string& data )
{
    return publish( data.data(), data.size() );
}

ShmBuffer Publisher::borrow( std::size_t size )
{
    if ( !impl_ || size == 0 )
    {
        return detail::ShmBufferAccess::makeHeap( size );
    }

    if ( size >= impl_->shmThreshold() )
    {
        std::string err;
        ShmBuffer buffer;
        if ( impl_->allocateShm( size, buffer, &err ) && buffer.valid() )
        {
            return buffer;
        }
    }
    return detail::ShmBufferAccess::makeHeap( size );
}

bool Publisher::publish( ShmBuffer&& buffer )
{
    if ( !impl_ )
    {
        return false;
    }

    // SHM 段（描述符路径）保持原语义；堆缓冲大消息走自动分块。
    if ( !buffer.isShm() && chunked_enabled_
         && buffer.size() > chunked_threshold_
         && !chunked::isChunkHeader( buffer.data(), buffer.size() ) )
    {
        return publishChunked( buffer.data(), buffer.size() );
    }
    return impl_->publish( std::move( buffer ) );
}

bool Publisher::publishChunked( const void* data, std::size_t size )
{
    const std::size_t chunk_size  = chunk_size_;
    const std::size_t chunk_count = ( size + chunk_size - 1 ) / chunk_size;
    if ( chunk_count == 0 || chunk_count > 0xFFFFFFFFull )
    {
        return false;
    }

    const std::uint64_t frame_id =
        chunked_frame_id_.fetch_add( 1, std::memory_order_relaxed ) + 1;

    // 复用同一块缓冲：头 + 一个分块
    std::vector<std::uint8_t> buf( sizeof( chunked::Header ) + chunk_size );

    const auto* base = static_cast<const uint8_t*>( data );
    for ( std::size_t i = 0; i < chunk_count; ++i )
    {
        const std::size_t offset = i * chunk_size;
        const std::size_t len    = std::min( chunk_size, size - offset );
        const std::size_t total  = sizeof( chunked::Header ) + len;

        chunked::Header h {};
        h.magic       = chunked::kMagic;
        h.version     = chunked::kVersion;
        h.header_size = static_cast<std::uint16_t>( sizeof( chunked::Header ) );
        h.frame_id    = frame_id;
        h.chunk_count = static_cast<std::uint32_t>( chunk_count );
        h.chunk_index = static_cast<std::uint32_t>( i );
        h.total_size  = static_cast<std::uint64_t>( size );
        h.offset      = static_cast<std::uint64_t>( offset );
        h.payload_size = static_cast<std::uint32_t>( len );
        h.flags        = ( i + 1 == chunk_count ) ? chunked::kFlagLast : 0u;

        std::memcpy( buf.data(), &h, sizeof( h ) );
        std::memcpy( buf.data() + sizeof( h ), base + offset, len );

        if ( !impl_->publish( buf.data(), total ) )
        {
            ++chunked_failures_;
            return false;
        }
        ++chunked_chunks_;
    }

    ++chunked_frames_;
    return true;
}

void Publisher::shutdown()
{
    if ( impl_ )
    {
        impl_->shutdown();
        impl_.reset();
    }
}

bool Publisher::isInitialized() const
{
    return impl_ != nullptr;
}

std::uint64_t Publisher::publishedCount() const
{
    return impl_ ? impl_->publishedCount() : 0;
}

ErrorCode Publisher::lastError() const
{
    return impl_ ? impl_->lastError() : ErrorCode::Ok;
}

std::uint64_t Publisher::shmPublishedCount() const
{
    return impl_ ? impl_->shmPublishedCount() : 0;
}

std::uint64_t Publisher::allocFailures() const
{
    return impl_ ? impl_->allocFailures() : 0;
}

std::uint64_t Publisher::chunkedFramesPublished() const
{
    return chunked_frames_.load( std::memory_order_relaxed );
}

std::uint64_t Publisher::chunkedChunksPublished() const
{
    return chunked_chunks_.load( std::memory_order_relaxed );
}

std::uint64_t Publisher::chunkedFailures() const
{
    return chunked_failures_.load( std::memory_order_relaxed );
}

}  // namespace yymw
