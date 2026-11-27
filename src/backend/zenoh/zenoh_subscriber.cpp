#include <zenoh.hxx>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "zenoh_backend.h"
#include "zenoh_shm_strategy.h"
#include "yyshm/envelope.h"
#include "yyshm/registry.h"

namespace yymw {
namespace {

/************************************************************************
 * @brief 把 zenoh::ZShm 适配为 yyshm::Segment
 *
 * ZShm 的拷贝是浅引用（z_shm_clone），因此 shared_ptr 持有它即可
 * 保证段在 Message 生命周期内有效；引用计数由 zenoh 自己维护。
 ************************************************************************/
#if defined( ZENOHCXX_ZENOHC ) && defined( Z_FEATURE_SHARED_MEMORY ) \
    && defined( Z_FEATURE_UNSTABLE_API )
class ZenohShmSegment final : public yyshm::Segment
{
public:
    explicit ZenohShmSegment( std::shared_ptr<zenoh::ZShm> shm )
        : shm_( std::move( shm ) )
    {
        desc_.finalize();
        desc_.protocol = static_cast<std::uint32_t>(
            yyshm::Protocol::ZenohNative );
        desc_.length = shm_->len();
    }

    [[nodiscard]] const yyshm::Descriptor& descriptor() const override
    {
        return desc_;
    }
    [[nodiscard]] void* base() override
    {
        return const_cast<std::uint8_t*>( shm_->data() );
    }
    [[nodiscard]] const void* base() const override { return shm_->data(); }
    [[nodiscard]] void* data() override
    {
        return const_cast<std::uint8_t*>( shm_->data() );
    }
    [[nodiscard]] const void* data() const override { return shm_->data(); }
    [[nodiscard]] std::size_t size() const override { return shm_->len(); }
    [[nodiscard]] std::size_t segment_size() const override
    {
        return shm_->len();
    }
    [[nodiscard]] bool writable() const override { return false; }
    [[nodiscard]] yyshm::Protocol protocol() const override
    {
        return yyshm::Protocol::ZenohNative;
    }
    [[nodiscard]] std::uint64_t generation() const override { return 0; }
    void retain() override {}
    void release() override {}
    [[nodiscard]] std::uint64_t refcount() const override { return 0; }

private:
    std::shared_ptr<zenoh::ZShm> shm_;
    yyshm::Descriptor             desc_;
};
#endif

}  // namespace

struct ZenohSubscriberBackend::Impl
{
    ZenohBackend* backend = nullptr;
    Subscriber::MessageHandler handler;

    std::unique_ptr<zenoh::KeyExpr>          key_expr;
    std::unique_ptr<zenoh::Subscriber<void>> subscriber;

    std::atomic<std::uint64_t> received{ 0 };
    std::atomic<std::uint64_t> shm_received{ 0 };
    std::atomic<std::uint64_t> attach_failures{ 0 };
    std::atomic<std::uint64_t> duplicates{ 0 };

    std::mutex mutex;
    std::unordered_set<std::uint64_t> seen;
    std::deque<std::uint64_t>         order;
    std::size_t                       window = 1024;

    bool initialized = false;

    bool is_duplicate( std::uint64_t msg_id )
    {
        if ( msg_id == 0 )
        {
            return false;
        }
        std::lock_guard<std::mutex> lk( mutex );
        if ( seen.count( msg_id ) != 0 )
        {
            return true;
        }
        seen.insert( msg_id );
        order.push_back( msg_id );
        while ( order.size() > window )
        {
            seen.erase( order.front() );
            order.pop_front();
        }
        return false;
    }

    void on_sample( const zenoh::Sample& sample )
    {
        if ( !handler )
        {
            return;
        }

        const auto& payload = sample.get_payload();
        const auto  key_sv  = sample.get_keyexpr().as_string_view();
        std::string sender( key_sv.data(), key_sv.size() );

        Message message;

#if defined( ZENOHCXX_ZENOHC ) && defined( Z_FEATURE_SHARED_MEMORY ) \
    && defined( Z_FEATURE_UNSTABLE_API )
        // Native SHM：zenoh 已把段引用交给 Sample
        if ( auto shm = payload.as_shm(); shm.has_value() )
        {
            auto owner = std::make_shared<zenoh::ZShm>( shm->get() );
            auto seg   = std::make_shared<ZenohShmSegment>( std::move( owner ) );
            message    = Message::make_shm( seg, 0, seg->size(), sender, 0, true );
            shm_received.fetch_add( 1, std::memory_order_relaxed );
        }
#endif

        if ( !message.valid() )
        {
            std::vector<std::uint8_t> raw( payload.size() );
            auto reader = payload.reader();
            if ( !raw.empty() )
            {
                reader.read( raw.data(), raw.size() );
            }

            yyshm::EnvelopeHeader header;
            std::size_t          body_offset = 0;
            if ( yyshm::decode_header( raw.data(), raw.size(), header,
                                      body_offset ) )
            {
                if ( header.type == yyshm::MsgType::Descriptor
                     || header.type == yyshm::MsgType::Release )
                {
                    if ( header.type == yyshm::MsgType::Release )
                    {
                        return;  // TODO: 长生命周期块的显式释放
                    }

                    yyshm::Descriptor desc;
                    std::uint64_t    msg_id = 0;
                    if ( yyshm::decode_descriptor( raw.data(),
                                                  raw.size(),
                                                  desc,
                                                  msg_id ) )
                    {
                        if ( is_duplicate( msg_id ) )
                        {
                            duplicates.fetch_add( 1,
                                                  std::memory_order_relaxed );
                            return;
                        }

                        auto* attacher =
                            yyshm::Registry::instance().attacher(
                                desc.protocol_enum() );
                        if ( attacher != nullptr )
                        {
                            yyshm::AttachOptions opts;
                            opts.read_only = true;
                            opts.fd_channel_address =
                                desc.protocol_enum() == yyshm::Protocol::Ashmem
                                    ? desc.name_string()
                                    : backend->get_config().shm.fd_channel;

                            std::string err;
                            auto seg = attacher->attach( desc, opts, &err );
                            if ( seg )
                            {
                                message = Message::make_shm( seg,
                                                             0,
                                                             desc.length,
                                                             sender,
                                                             msg_id );
                                shm_received.fetch_add(
                                    1, std::memory_order_relaxed );
                            }
                            else
                            {
                                attach_failures.fetch_add(
                                    1, std::memory_order_relaxed );
                            }
                        }
                    }

                    if ( !message.valid() )
                    {
                        // 描述符解码/attach 失败：丢弃，绝不能把描述符
                        // 当作业务数据回调给上层。
                        return;
                    }
                }
                else if ( header.type == yyshm::MsgType::InlineCopy )
                {
                    if ( is_duplicate( header.msg_id ) )
                    {
                        duplicates.fetch_add( 1, std::memory_order_relaxed );
                        return;
                    }
                    message = Message::make_copy( raw.data() + body_offset,
                                                  header.body_len,
                                                  sender,
                                                  header.msg_id );
                }
            }

            if ( !message.valid() )
            {
                message = Message::make_copy( raw.data(), raw.size(), sender, 0 );
            }
        }

        if ( message.valid() )
        {
            received.fetch_add( 1, std::memory_order_relaxed );
            handler( message );
        }
    }
};

ZenohSubscriberBackend::ZenohSubscriberBackend()
    : pimpl_( std::make_unique<Impl>() )
{
}

ZenohSubscriberBackend::~ZenohSubscriberBackend() = default;

bool ZenohSubscriberBackend::initialize( ZenohBackend* backend,
                                         const std::string& topic,
                                         Subscriber::MessageHandler handler )
{
    if ( backend == nullptr || backend->session() == nullptr || !handler )
    {
        return false;
    }
    try
    {
        pimpl_->backend  = backend;
        pimpl_->handler  = std::move( handler );
        pimpl_->window   = backend->get_config().shm.dedup_window;
        pimpl_->key_expr = std::make_unique<zenoh::KeyExpr>( topic );

        pimpl_->subscriber = std::make_unique<zenoh::Subscriber<void>>(
            backend->session()->declare_subscriber(
                *pimpl_->key_expr,
                [ this ]( const zenoh::Sample& sample )
                { pimpl_->on_sample( sample ); },
                [] {} ) );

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

void ZenohSubscriberBackend::shutdown()
{
    if ( pimpl_->subscriber )
    {
        try
        {
            std::move( *pimpl_->subscriber ).undeclare();
        }
        catch ( ... )
        {
        }
    }
    pimpl_->subscriber.reset();
    pimpl_->key_expr.reset();

    if ( pimpl_->backend != nullptr )
    {
        pimpl_->backend->release();
        pimpl_->backend = nullptr;
    }
    pimpl_->initialized = false;
}

std::uint64_t ZenohSubscriberBackend::received_count() const
{
    return pimpl_->received.load( std::memory_order_relaxed );
}

std::uint64_t ZenohSubscriberBackend::shm_received_count() const
{
    return pimpl_->shm_received.load( std::memory_order_relaxed );
}

std::uint64_t ZenohSubscriberBackend::attach_failures() const
{
    return pimpl_->attach_failures.load( std::memory_order_relaxed );
}

std::uint64_t ZenohSubscriberBackend::duplicate_dropped() const
{
    return pimpl_->duplicates.load( std::memory_order_relaxed );
}

}  // namespace yymw
