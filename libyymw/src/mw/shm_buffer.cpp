/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   ShmBuffer 实现（堆缓冲与共享内存缓冲）
 * @file    shm_buffer.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/shm_buffer.h"

#include <cstring>
#include <memory>
#include <vector>

#include "yymw/message.h"
#include "yyshm/provider.h"
#include "yyshm/segment.h"

namespace yymw {

struct ShmBuffer::Impl
{
    bool shm = false;
    std::vector<std::uint8_t> heap;

    yyshm::Provider* provider = nullptr;
    yyshm::SegmentPtr seg;
    yyshm::Descriptor desc {};
    void* data       = nullptr;
    std::size_t size = 0;
    bool released    = false;
};

ShmBuffer::ShmBuffer() = default;

ShmBuffer::ShmBuffer( std::unique_ptr<Impl> impl )
    : impl_( std::move( impl ) )
{
}

ShmBuffer::~ShmBuffer()
{
    release();
}

ShmBuffer::ShmBuffer( ShmBuffer&& ) noexcept            = default;
ShmBuffer& ShmBuffer::operator=( ShmBuffer&& ) noexcept = default;

bool ShmBuffer::valid() const
{
    return impl_ != nullptr && impl_->data != nullptr && impl_->size > 0;
}

void* ShmBuffer::data()
{
    return impl_ ? impl_->data : nullptr;
}

const void* ShmBuffer::data() const
{
    return impl_ ? impl_->data : nullptr;
}

std::size_t ShmBuffer::size() const
{
    return impl_ ? impl_->size : 0;
}

bool ShmBuffer::isShm() const
{
    return impl_ && impl_->shm;
}

yyshm::Protocol ShmBuffer::protocol() const
{
    return impl_ ? impl_->desc.protocolEnum() : yyshm::Protocol::Invalid;
}

void ShmBuffer::release()
{
    if ( !impl_ || impl_->released )
    {
        return;
    }
    impl_->released = true;
    if ( impl_->shm && impl_->provider != nullptr )
    {
        impl_->provider->deallocate( impl_->desc );
    }
    impl_->seg.reset();
    impl_->data = nullptr;
    impl_->size = 0;
}

namespace detail {

ShmBuffer ShmBufferAccess::makeHeap( std::size_t size )
{
    auto impl = std::make_unique<ShmBuffer::Impl>();
    impl->shm = false;
    impl->heap.assign( size, 0 );
    impl->data = impl->heap.data();
    impl->size = size;
    return ShmBuffer( std::move( impl ) );
}

ShmBuffer ShmBufferAccess::makeShm( yyshm::Provider& provider,
                                     std::size_t size,
                                     std::string* err )
{
    auto impl      = std::make_unique<ShmBuffer::Impl>();
    impl->shm      = true;
    impl->provider = &provider;

    void* data = nullptr;
    if ( !provider.allocate( size, impl->desc, &data ) )
    {
        if ( err )
        {
            *err = "shm: provider allocate failed";
        }
        return ShmBuffer {};
    }
    impl->data = data;
    impl->size = size;
    return ShmBuffer( std::move( impl ) );
}

bool ShmBufferAccess::inspect( const ShmBuffer& buf,
                               yyshm::Descriptor* out_desc,
                               void** out_data,
                               std::size_t* out_len )
{
    if ( !buf.impl_ || !buf.impl_->data )
    {
        return false;
    }
    if ( out_desc )
    {
        *out_desc = buf.impl_->desc;
    }
    if ( out_data )
    {
        *out_data = buf.impl_->data;
    }
    if ( out_len )
    {
        *out_len = buf.impl_->size;
    }
    return true;
}

ShmBuffer ShmBufferAccess::makeView( const Message& m,
                                      std::size_t offset,
                                      std::size_t length )
{
    if ( !m.isShm() || m.data() == nullptr || offset > m.size() )
    {
        return ShmBuffer {};
    }
    const std::size_t avail = m.size() - offset;
    if ( length == 0 )
    {
        length = avail;
    }
    if ( length > avail )
    {
        return ShmBuffer {};
    }
    auto seg = m.segment();
    if ( !seg )
    {
        return ShmBuffer {};
    }
    auto impl      = std::make_unique<ShmBuffer::Impl>();
    impl->shm      = true;
    impl->provider = nullptr;
    impl->seg      = std::move( seg );
    impl->data = static_cast<std::uint8_t*>( const_cast<void*>( m.data() ) )
                 + offset;
    impl->size = length;
    return ShmBuffer( std::move( impl ) );
}

}  // namespace detail

ShmBuffer shmBufferView( const Message& m,
                         std::size_t offset,
                         std::size_t length )
{
    return detail::ShmBufferAccess::makeView( m, offset, length );
}

}  // namespace yymw
