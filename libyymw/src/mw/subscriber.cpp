/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   重组完成 → 以完整帧回调业务（Message 拷贝缓冲，回调期间有效）
 * @file    subscriber.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/subscriber.h"

#include "yymw/backend.h"
#include "yymw/chunk_reassembler.h"

namespace yymw {

Subscriber::Subscriber( const ChunkedConfig& chunked, MessageHandler handler )
    : handler_( std::move( handler ) )
    , chunked_enabled_( chunked.enabled )
    , reassembler_( std::make_unique<ChunkReassembler>() )
{
    // 重组完成 → 以完整帧回调业务（Message 拷贝缓冲，回调期间有效）
    reassembler_->set_handler(
        [ this ]( std::uint64_t frame_id,
                  const void* data,
                  std::size_t size,
                  const std::string& sender )
        {
            ++chunked_frames_;
            if ( handler_ )
            {
                handler_( Message::make_copy( data, size, sender, frame_id ) );
            }
        } );
}

Subscriber::~Subscriber()
{
    // 显式先停后端（undeclare 会 drain 进行中的回调），再让成员按声明逆序
    // 析构——避免回调线程访问已析构的重组机。
    shutdown();
}

Subscriber::Subscriber( Subscriber&& other ) noexcept
    : impl_( std::move( other.impl_ ) )
    , handler_( std::move( other.handler_ ) )
    , reassembler_( std::move( other.reassembler_ ) )
    , chunked_enabled_( other.chunked_enabled_ )
    , chunked_frames_( other.chunked_frames_.load( std::memory_order_relaxed ) )
    , chunked_chunks_( other.chunked_chunks_.load( std::memory_order_relaxed ) )
{
}

Subscriber& Subscriber::operator=( Subscriber&& other ) noexcept
{
    if ( this != &other )
    {
        impl_            = std::move( other.impl_ );
        handler_         = std::move( other.handler_ );
        reassembler_     = std::move( other.reassembler_ );
        chunked_enabled_ = other.chunked_enabled_;
        chunked_frames_.store(
            other.chunked_frames_.load( std::memory_order_relaxed ),
            std::memory_order_relaxed );
        chunked_chunks_.store(
            other.chunked_chunks_.load( std::memory_order_relaxed ),
            std::memory_order_relaxed );
    }
    return *this;
}

void Subscriber::shutdown()
{
    if ( impl_ )
    {
        impl_->shutdown();
        impl_.reset();
    }
}

bool Subscriber::is_initialized() const
{
    return impl_ != nullptr;
}

void Subscriber::set_backend( std::unique_ptr<ISubscriberBackend> backend )
{
    impl_ = std::move( backend );
}

void Subscriber::on_backend_message( const Message& msg )
{
    // 自动重组：带有效块头的消息进入重组机，收齐后以完整帧回调；
    // 普通消息与重组后的完整帧直接透传。
    if ( chunked_enabled_
         && chunked::is_chunk_header( msg.data(), msg.size() ) )
    {
        if ( reassembler_->feed( msg.data(), msg.size(), msg.sender() ) )
        {
            ++chunked_chunks_;
            return;
        }
    }
    if ( handler_ )
    {
        handler_( msg );
    }
}

std::uint64_t Subscriber::received_count() const
{
    return impl_ ? impl_->received_count() : 0;
}

std::uint64_t Subscriber::shm_received_count() const
{
    return impl_ ? impl_->shm_received_count() : 0;
}

std::uint64_t Subscriber::attach_failures() const
{
    return impl_ ? impl_->attach_failures() : 0;
}

std::uint64_t Subscriber::duplicate_dropped() const
{
    return impl_ ? impl_->duplicate_dropped() : 0;
}

std::uint64_t Subscriber::chunked_frames() const
{
    return chunked_frames_.load( std::memory_order_relaxed );
}

std::uint64_t Subscriber::chunked_chunks() const
{
    return chunked_chunks_.load( std::memory_order_relaxed );
}

std::uint64_t Subscriber::chunked_dropped_frames() const
{
    return reassembler_->dropped_frames();
}

std::uint64_t Subscriber::chunked_malformed_chunks() const
{
    return reassembler_->malformed_chunks();
}

}  // namespace yymw
