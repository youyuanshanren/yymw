#include "yymw/publisher.h"

#include <string>

#include "../backend_base.h"

namespace yymw {

Publisher::Publisher( std::unique_ptr<IPublisherBackend> backend )
    : impl_( std::move( backend ) )
{
}

Publisher::~Publisher() = default;

Publisher::Publisher( Publisher&& ) noexcept            = default;
Publisher& Publisher::operator=( Publisher&& ) noexcept = default;

bool Publisher::publish( const void* data, std::size_t size )
{
    return impl_ != nullptr && impl_->publish( data, size );
}

bool Publisher::publish( const std::string& data )
{
    return publish( data.data(), data.size() );
}

ShmBuffer Publisher::borrow( std::size_t size )
{
    if ( !impl_ || size == 0 )
    {
        return detail::ShmBufferAccess::make_heap( size );
    }

    if ( size >= impl_->shm_threshold() )
    {
        std::string err;
        ShmBuffer buffer;
        if ( impl_->allocate_shm( size, buffer, &err ) && buffer.valid() )
        {
            return buffer;
        }
    }
    return detail::ShmBufferAccess::make_heap( size );
}

bool Publisher::publish( ShmBuffer&& buffer )
{
    if ( !impl_ )
    {
        return false;
    }
    return impl_->publish( std::move( buffer ) );
}

void Publisher::shutdown()
{
    if ( impl_ )
    {
        impl_->shutdown();
        impl_.reset();
    }
}

bool Publisher::is_initialized() const
{
    return impl_ != nullptr;
}

std::uint64_t Publisher::published_count() const
{
    return impl_ ? impl_->published_count() : 0;
}

std::uint64_t Publisher::shm_published_count() const
{
    return impl_ ? impl_->shm_published_count() : 0;
}

std::uint64_t Publisher::alloc_failures() const
{
    return impl_ ? impl_->alloc_failures() : 0;
}

}  // namespace yymw
