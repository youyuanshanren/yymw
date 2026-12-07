/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   扩展元数据（DESIGN §4.5）
 * @file    message.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/message.h"

#include <cstring>
#include <memory>
#include <vector>

namespace yymw {

struct Message::Impl
{
    std::shared_ptr<std::vector<std::uint8_t>> owned;  ///< 拷贝模式
    yyshm::SegmentPtr segment;                         ///< SHM 模式
    std::size_t offset = 0;
    std::size_t length = 0;
    const void* data   = nullptr;
    std::string sender;
    std::uint64_t msg_id = 0;
    bool shm             = false;
    bool native          = false;
    // 扩展元数据（DESIGN §4.5）
    std::string topic;
    std::string source_node;
    std::string transport;
    std::uint64_t seq = 0;
};

Message::Message()                                = default;
Message::~Message()                               = default;
Message::Message( const Message& )                = default;
Message& Message::operator=( const Message& )     = default;
Message::Message( Message&& ) noexcept            = default;
Message& Message::operator=( Message&& ) noexcept = default;

const void* Message::data() const
{
    return impl_ ? impl_->data : nullptr;
}

std::size_t Message::size() const
{
    return impl_ ? impl_->length : 0;
}

bool Message::is_shm() const
{
    return impl_ && impl_->shm;
}

const std::string& Message::sender() const
{
    static const std::string kEmpty;
    return impl_ ? impl_->sender : kEmpty;
}

const yyshm::Descriptor* Message::descriptor() const
{
    if ( !impl_ || !impl_->segment || impl_->native )
    {
        return nullptr;
    }
    return &impl_->segment->descriptor();
}

yyshm::SegmentPtr Message::segment() const
{
    return impl_ ? impl_->segment : nullptr;
}

std::uint64_t Message::msg_id() const
{
    return impl_ ? impl_->msg_id : 0;
}

const std::string& Message::topic() const
{
    static const std::string kEmpty;
    return impl_ ? impl_->topic : kEmpty;
}

const std::string& Message::source_node() const
{
    static const std::string kEmpty;
    return impl_ ? impl_->source_node : kEmpty;
}

const std::string& Message::transport() const
{
    static const std::string kEmpty;
    return impl_ ? impl_->transport : kEmpty;
}

std::uint64_t Message::seq() const
{
    return impl_ ? impl_->seq : 0;
}

bool Message::valid() const
{
    return impl_ && impl_->data != nullptr;
}

Message Message::make_copy( const void* data,
                            std::size_t size,
                            std::string sender,
                            std::uint64_t msg_id,
                            std::string topic,
                            std::string source_node,
                            std::string transport,
                            std::uint64_t seq )
{
    Message msg;
    msg.impl_        = std::make_shared<Impl>();
    msg.impl_->owned = std::make_shared<std::vector<std::uint8_t>>( size );
    if ( data != nullptr && size > 0 )
    {
        std::memcpy( msg.impl_->owned->data(), data, size );
    }
    msg.impl_->data        = msg.impl_->owned->data();
    msg.impl_->length      = size;
    msg.impl_->sender      = std::move( sender );
    msg.impl_->msg_id      = msg_id;
    msg.impl_->shm         = false;
    msg.impl_->topic       = std::move( topic );
    msg.impl_->source_node = std::move( source_node );
    msg.impl_->transport   = std::move( transport );
    msg.impl_->seq         = seq;
    return msg;
}

Message Message::make_shm( yyshm::SegmentPtr segment,
                           std::size_t offset,
                           std::size_t length,
                           std::string sender,
                           std::uint64_t msg_id,
                           bool native,
                           std::string topic,
                           std::string source_node,
                           std::string transport,
                           std::uint64_t seq )
{
    Message msg;
    if ( !segment )
    {
        return msg;
    }
    msg.impl_          = std::make_shared<Impl>();
    msg.impl_->segment = std::move( segment );
    msg.impl_->offset  = offset;
    msg.impl_->length  = length;
    msg.impl_->data =
        static_cast<const std::uint8_t*>( msg.impl_->segment->data() ) + offset;
    msg.impl_->sender      = std::move( sender );
    msg.impl_->msg_id      = msg_id;
    msg.impl_->shm         = true;
    msg.impl_->native      = native;
    msg.impl_->topic       = std::move( topic );
    msg.impl_->source_node = std::move( source_node );
    msg.impl_->transport   = std::move( transport );
    msg.impl_->seq         = seq;
    return msg;
}

Message Message::make_invalid()
{
    return Message {};
}

}  // namespace yymw
