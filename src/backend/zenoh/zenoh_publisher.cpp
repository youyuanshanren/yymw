#include <zenoh.hxx>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "zenoh_backend.h"
#include "zenoh_shm_strategy.h"
#include "yyshm/envelope.h"
#include "yymw/shm_buffer.h"

namespace yymw {

struct ZenohPublisherBackend::Impl
{
    ZenohBackend* backend = nullptr;

    std::unique_ptr<zenoh::KeyExpr>   key_expr;
    std::unique_ptr<zenoh::Publisher> publisher;

    std::atomic<std::uint64_t> msg_id{ 0 };
    std::atomic<std::uint64_t> published{ 0 };
    std::atomic<std::uint64_t> shm_published{ 0 };
    std::atomic<std::uint64_t> alloc_failures{ 0 };

    bool initialized = false;

    std::uint64_t next_msg_id()
    {
        return msg_id.fetch_add( 1, std::memory_order_relaxed ) + 1;
    }
};

ZenohPublisherBackend::ZenohPublisherBackend()
    : pimpl_( std::make_unique<Impl>() )
{
}

ZenohPublisherBackend::~ZenohPublisherBackend() = default;

bool ZenohPublisherBackend::initialize( ZenohBackend* backend,
                                        const std::string& topic )
{
    if ( backend == nullptr || backend->session() == nullptr )
    {
        return false;
    }
    try
    {
        pimpl_->backend  = backend;
        pimpl_->key_expr = std::make_unique<zenoh::KeyExpr>( topic );

        zenoh::Session::PublisherOptions options;
        if ( backend->get_config().reliability == Reliability::Reliable )
        {
            options.congestion_control = Z_CONGESTION_CONTROL_BLOCK;
        }
        else
        {
            options.congestion_control = Z_CONGESTION_CONTROL_DROP;
        }

        pimpl_->publisher = std::make_unique<zenoh::Publisher>(
            backend->session()->declare_publisher( *pimpl_->key_expr,
                                                   std::move( options ) ) );
        backend->acquire();
        pimpl_->initialized = true;
        return true;
    }
    catch ( const zenoh::ZException& )
    {
        return false;
    }
    catch ( ... )
    {
        return false;
    }
}

bool ZenohPublisherBackend::publish( const void* data, std::size_t size )
{
    if ( !pimpl_->initialized || pimpl_->publisher == nullptr )
    {
        return false;
    }
    try
    {
        zenoh::Bytes payload(
            std::string( static_cast<const char*>( data ), size ) );
        pimpl_->publisher->put( std::move( payload ) );
        pimpl_->published.fetch_add( 1, std::memory_order_relaxed );
        return true;
    }
    catch ( ... )
    {
        return false;
    }
}

bool ZenohPublisherBackend::publish( ShmBuffer&& buffer )
{
    if ( !pimpl_->initialized || pimpl_->publisher == nullptr )
    {
        return false;
    }

    if ( !buffer.valid() )
    {
        return false;
    }

    // ------------------------------------------------------------------
    // Native：buffer 内部持有 zenoh::ZShmMut
    // ------------------------------------------------------------------
#if defined( ZENOHCXX_ZENOHC ) && defined( Z_FEATURE_SHARED_MEMORY ) \
    && defined( Z_FEATURE_UNSTABLE_API )
    if ( auto* strategy = pimpl_->backend->shm_strategy();
         strategy != nullptr && strategy->is_native() )
    {
        void* handle = detail::ShmBufferAccess::native_handle( buffer );
        if ( handle != nullptr )
        {
            auto* mut = static_cast<zenoh::ZShmMut*>( handle );
            try
            {
                zenoh::Bytes payload( std::move( *mut ) );
                pimpl_->publisher->put( std::move( payload ) );
                buffer.release();
                pimpl_->published.fetch_add( 1, std::memory_order_relaxed );
                pimpl_->shm_published.fetch_add( 1,
                                                 std::memory_order_relaxed );
                return true;
            }
            catch ( ... )
            {
                return false;
            }
        }
    }
#endif

    // ------------------------------------------------------------------
    // 堆缓冲：直接走拷贝
    // ------------------------------------------------------------------
    if ( !buffer.is_shm() )
    {
        return publish( buffer.data(), buffer.size() );
    }

    // ------------------------------------------------------------------
    // External：只发送描述符
    // ------------------------------------------------------------------
    yyshm::Descriptor desc;
    void*            data = nullptr;
    std::size_t      len  = 0;
    if ( !detail::ShmBufferAccess::inspect( buffer, &desc, &data, &len ) )
    {
        return false;
    }

    try
    {
        const auto envelope = yyshm::encode_descriptor(
            desc, yyshm::MsgType::Descriptor, pimpl_->next_msg_id() );
        zenoh::Bytes payload(
            std::string( reinterpret_cast<const char*>( envelope.data() ),
                         envelope.size() ) );
        pimpl_->publisher->put( std::move( payload ) );
        pimpl_->published.fetch_add( 1, std::memory_order_relaxed );
        pimpl_->shm_published.fetch_add( 1, std::memory_order_relaxed );
        return true;
    }
    catch ( ... )
    {
        return false;
    }
}

bool ZenohPublisherBackend::allocate_shm( std::size_t size,
                                          ShmBuffer& out,
                                          std::string* err )
{
    if ( pimpl_->backend == nullptr )
    {
        return false;
    }
    auto* strategy = pimpl_->backend->shm_strategy();
    if ( strategy == nullptr || strategy->mode() == ShmMode::Disabled )
    {
        return false;
    }
    if ( !strategy->allocate( size, out, err ) )
    {
        pimpl_->alloc_failures.fetch_add( 1, std::memory_order_relaxed );
        return false;
    }
    return true;
}

std::size_t ZenohPublisherBackend::shm_threshold() const
{
    return pimpl_->backend != nullptr
               ? pimpl_->backend->get_config().shm.threshold
               : 0;
}

void ZenohPublisherBackend::shutdown()
{
    if ( pimpl_->publisher )
    {
        try
        {
            std::move( *pimpl_->publisher ).undeclare();
        }
        catch ( ... )
        {
        }
    }
    pimpl_->publisher.reset();
    pimpl_->key_expr.reset();

    if ( pimpl_->backend != nullptr )
    {
        pimpl_->backend->release();
        pimpl_->backend = nullptr;
    }
    pimpl_->initialized = false;
}

std::uint64_t ZenohPublisherBackend::published_count() const
{
    return pimpl_->published.load( std::memory_order_relaxed );
}

std::uint64_t ZenohPublisherBackend::shm_published_count() const
{
    return pimpl_->shm_published.load( std::memory_order_relaxed );
}

std::uint64_t ZenohPublisherBackend::alloc_failures() const
{
    return pimpl_->alloc_failures.load( std::memory_order_relaxed );
}

}  // namespace yymw
