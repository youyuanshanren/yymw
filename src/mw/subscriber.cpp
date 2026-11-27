#include "yymw/subscriber.h"

#include "../backend_base.h"

namespace yymw {

Subscriber::Subscriber( std::unique_ptr<ISubscriberBackend> backend )
    : impl_( std::move( backend ) )
{
}

Subscriber::~Subscriber() = default;

Subscriber::Subscriber( Subscriber&& ) noexcept            = default;
Subscriber& Subscriber::operator=( Subscriber&& ) noexcept = default;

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

}  // namespace yymw
