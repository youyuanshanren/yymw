/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   / Native（zenoh ZShmMut）模式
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

#include "yyshm/provider.h"

namespace yymw {

struct ShmBuffer::Impl
{
    bool shm = false;
    std::vector<std::uint8_t> heap;

    yyshm::Provider* provider = nullptr;
    yyshm::Descriptor desc {};
    void* data       = nullptr;
    std::size_t size = 0;
    bool released    = false;

    /// Native（zenoh ZShmMut）模式
    std::shared_ptr<void> owner;
    std::function<void()> release_fn;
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

bool ShmBuffer::is_shm() const
{
    return impl_ && impl_->shm;
}

yyshm::Protocol ShmBuffer::protocol() const
{
    return impl_ ? impl_->desc.protocol_enum() : yyshm::Protocol::Invalid;
}

void ShmBuffer::release()
{
    if ( !impl_ || impl_->released )
    {
        return;
    }
    impl_->released = true;
    if ( impl_->release_fn )
    {
        impl_->release_fn();
    }
    else if ( impl_->shm && impl_->provider != nullptr )
    {
        impl_->provider->deallocate( impl_->desc );
    }
    impl_->data = nullptr;
    impl_->size = 0;
}

namespace detail {

ShmBuffer ShmBufferAccess::make_heap( std::size_t size )
{
    auto impl = std::make_unique<ShmBuffer::Impl>();
    impl->shm = false;
    impl->heap.assign( size, 0 );
    impl->data = impl->heap.data();
    impl->size = size;
    return ShmBuffer( std::move( impl ) );
}

ShmBuffer ShmBufferAccess::make_shm( yyshm::Provider& provider,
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

ShmBuffer ShmBufferAccess::make_native( std::size_t size,
                                        void* data,
                                        std::shared_ptr<void> owner,
                                        std::function<void()> release_fn )
{
    auto impl        = std::make_unique<ShmBuffer::Impl>();
    impl->shm        = true;
    impl->data       = data;
    impl->size       = size;
    impl->owner      = std::move( owner );
    impl->release_fn = std::move( release_fn );
    impl->desc.finalize();
    impl->desc.protocol =
        static_cast<std::uint32_t>( yyshm::Protocol::ZenohNative );
    impl->desc.length = size;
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

void* ShmBufferAccess::native_handle( const ShmBuffer& buf )
{
    return buf.impl_ ? buf.impl_->owner.get() : nullptr;
}

}  // namespace detail

}  // namespace yymw
