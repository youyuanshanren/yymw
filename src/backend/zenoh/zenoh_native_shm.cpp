#include "zenoh_shm_strategy.h"

#include <zenoh.hxx>

#include <memory>
#include <string>

// 注意：必须在包含 zenoh.hxx 之后再判断这些特性宏
#if defined( ZENOHCXX_ZENOHC ) && defined( Z_FEATURE_SHARED_MEMORY ) \
    && defined( Z_FEATURE_UNSTABLE_API )

#include "yymw/shm_buffer.h"

namespace yymw {
namespace {

/************************************************************************
 * @brief Native 策略 — zenoh-c 原生 SHM
 *
 * 分配：PosixShmProvider::alloc_gc_defrag_blocking() → ZShmMut
 * 发送：Bytes(ZShmMut&&)，zenoh 负责跨进程引用计数
 * 接收：payload.as_shm() → ZShm，由 ZenohShmSegment 适配
 ************************************************************************/
class NativeShmStrategy final : public ShmStrategy
{
public:
    [[nodiscard]] ShmMode mode() const override { return ShmMode::Native; }
    [[nodiscard]] bool is_native() const override { return true; }

    bool initialize( const ShmConfig& cfg, std::string* err ) override
    {
        cfg_ = cfg;
        try
        {
            provider_ = std::make_unique<zenoh::PosixShmProvider>(
                cfg.segment_size );
            return true;
        }
        catch ( const zenoh::ZException& e )
        {
            if ( err ) { *err = e.what(); }
            return false;
        }
    }

    bool allocate( std::size_t size,
                   ShmBuffer& out,
                   std::string* err ) override
    {
        if ( !provider_ )
        {
            return false;
        }
        try
        {
            auto result = provider_->alloc_gc_defrag_blocking( size );
            auto* mut   = std::get_if<zenoh::ZShmMut>( &result );
            if ( mut == nullptr )
            {
                if ( err ) { *err = "shm: zenoh allocation failed"; }
                return false;
            }

            auto owner = std::make_shared<zenoh::ZShmMut>( std::move( *mut ) );
            out = detail::ShmBufferAccess::make_native(
                owner->len(), owner->data(), owner, {} );
            return out.valid();
        }
        catch ( const zenoh::ZException& e )
        {
            if ( err ) { *err = e.what(); }
            return false;
        }
    }

    void shutdown() override { provider_.reset(); }

private:
    ShmConfig cfg_;
    std::unique_ptr<zenoh::PosixShmProvider> provider_;
};

}  // namespace

std::unique_ptr<ShmStrategy> make_native_shm_strategy( const ShmConfig& cfg,
                                                       std::string* err )
{
    auto strategy = std::make_unique<NativeShmStrategy>();
    if ( !strategy->initialize( cfg, err ) )
    {
        return nullptr;
    }
    return strategy;
}

}  // namespace yymw

#else  // !YYMW_HAS_NATIVE_SHM

namespace yymw {

std::unique_ptr<ShmStrategy> make_native_shm_strategy( const ShmConfig&,
                                                       std::string* err )
{
    if ( err )
    {
        *err = "shm: zenoh native SHM not available "
               "(need zenohc + shared-memory + unstable)";
    }
    return nullptr;
}

}  // namespace yymw

#endif
