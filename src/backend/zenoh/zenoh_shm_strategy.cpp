#include "zenoh_shm_strategy.h"

// 需要该头文件来获得 ZENOHCXX_ZENOHC / Z_FEATURE_SHARED_MEMORY 等宏
#include <cstdint>
#include <memory>
#include <string>
#include <zenoh.hxx>

#include "yymw/shm_buffer.h"
#include "yyshm/pool.h"
#include "yyshm/registry.h"

namespace yymw {
namespace {

/************************************************************************
 * @brief Copy 策略 — 只分配堆缓冲
 ************************************************************************/
class CopyShmStrategy final : public ShmStrategy
{
public:
    [[nodiscard]] ShmMode mode() const override { return ShmMode::Disabled; }

    [[nodiscard]] bool is_native() const override { return false; }

    bool initialize(const ShmConfig&, std::string*) override { return true; }

    bool allocate(std::size_t size, ShmBuffer& out, std::string*) override
    {
        out = detail::ShmBufferAccess::make_heap(size);
        return out.valid();
    }

    void shutdown() override {}
};

/************************************************************************
 * @brief External 策略 — 自研段 + 描述符
 ************************************************************************/
class ExternalShmStrategy final : public ShmStrategy
{
public:
    [[nodiscard]] ShmMode mode() const override { return ShmMode::External; }

    [[nodiscard]] bool is_native() const override { return false; }

    bool initialize(const ShmConfig& cfg, std::string* err) override
    {
        cfg_ = cfg;

        yyshm::ProviderConfig pc;
        pc.segment_size = cfg.segment_size;
        pc.max_chunk = cfg.max_chunk;
        pc.alignment = cfg.alignment;
        pc.name_prefix = cfg.name_prefix;
        pc.fd_channel_address = cfg.fd_channel;
        pc.allow_any_peer_uid = cfg.allow_any_peer_uid;
        pc.device = cfg.device;
        pc.retire_grace_ms = cfg.retire_grace_ms;

        if (cfg.alloc_mode == ShmAllocMode::Pooled) {
            pc.pooled = true;
            pc.pool_slot_size = cfg.pool_slot_size;
            pc.pool_slot_count = cfg.pool_slot_count;
            pc.pool_wait_ms = cfg.pool_wait_ms;
            pc.pool_retire_grace_ms = cfg.pool_retire_grace_ms;

            if (cfg.pool_slot_size == 0) {
                // slot 大小按首帧自动决定；先用 segment_size 兜底，
                // 池总大小仍超限时报明确错误
                if (pc.segment_size > pc.max_chunk) {
                    pc.max_chunk = pc.segment_size;
                }
            } else {
                // 内层 one-shot provider 必须允许一次性分配整个池
                const std::size_t pool_size = yyshm::pool_total_size(
                    cfg.pool_slot_size, static_cast<std::uint32_t>(cfg.pool_slot_count));
                if (pool_size > pc.max_chunk) {
                    pc.max_chunk = pool_size;
                }
            }
        }
#if defined(__ANDROID__)
        pc.enable_fd_channel = true;  // ashmem 必须传 fd
#endif

        if (!yyshm::Registry::instance().bootstrap(pc, err)) {
            return false;
        }

        // 注入的自定义共享内存实现（厂商内置机制）：初始化并注册进
        // Registry，choose_protocol() 会优先选中其 protocol()。
        // attacher 必须同时提供，否则对端无法 attach。
        if (cfg.custom_provider) {
            if (!cfg.custom_attacher) {
                if (err != nullptr) {
                    *err = "shm: custom_provider requires a matching custom_attacher";
                }
                return false;
            }
            if (!cfg.custom_provider->init(pc, err)) {
                return false;
            }
            yyshm::Registry::instance().register_provider(cfg.custom_provider);
            yyshm::Registry::instance().register_attacher(cfg.custom_attacher);
            custom_protocol_ = cfg.custom_provider->protocol();
        }

        protocol_ = choose_protocol(cfg, custom_protocol_);
        if (protocol_ == yyshm::Protocol::Invalid) {
            if (err) {
                *err = "shm: no available provider";
            }
            return false;
        }

        if (cfg.alloc_mode == ShmAllocMode::Pooled) {
            auto inner_provider = yyshm::Registry::instance().provider_shared(protocol_);
            auto inner_attacher = yyshm::Registry::instance().attacher_shared(protocol_);
            if (!inner_provider || !inner_attacher) {
                if (err) {
                    *err = "shm: pool inner implementation missing";
                }
                return false;
            }

            auto pooled_provider = std::make_shared<yyshm::PooledProvider>(inner_provider);
            auto pooled_attacher = std::make_shared<yyshm::PooledAttacher>(inner_attacher);

            if (!pooled_provider->init(pc, err)) {
                return false;
            }

            yyshm::Registry::instance().register_provider(pooled_provider);
            yyshm::Registry::instance().register_attacher(pooled_attacher);
            provider_ = pooled_provider.get();
            return true;
        }

        provider_ = yyshm::Registry::instance().provider(protocol_);
        return provider_ != nullptr;
    }

    bool allocate(std::size_t size, ShmBuffer& out, std::string* err) override
    {
        if (provider_ == nullptr) {
            return false;
        }
        out = detail::ShmBufferAccess::make_shm(*provider_, size, err);
        return out.valid();
    }

    [[nodiscard]] yyshm::Provider* provider() const override { return provider_; }

    void shutdown() override
    {
        if (provider_ != nullptr) {
            provider_->shutdown();
            provider_ = nullptr;
        }
    }

private:
    static yyshm::Protocol protocol_from_name(const std::string& name)
    {
        if (name == "posix") {
            return yyshm::Protocol::Posix;
        }
        if (name == "ashmem") {
            return yyshm::Protocol::Ashmem;
        }
        if (name == "memfd") {
            return yyshm::Protocol::Memfd;
        }
        if (name == "qnx-posix") {
            return yyshm::Protocol::QnxPosix;
        }
        if (name == "qnx-typed-mem") {
            return yyshm::Protocol::QnxTypedMem;
        }
        if (name == "win32") {
            return yyshm::Protocol::Win32;
        }
        if (name == "dmabuf" || name == "gralloc") {
            return yyshm::Protocol::Dmabuf;
        }
        // 自定义协议编号（外部已通过 Registry 注册的厂商实现），
        // 如 "custom:0x10001"；十进制 / 0x 十六进制均可。
        if (name.rfind("custom:", 0) == 0) {
            const std::string id_text = name.substr(7);
            if (id_text.empty()) {
                return yyshm::Protocol::Invalid;
            }
            try {
                std::size_t pos = 0;
                const auto id = std::stoul(id_text, &pos, 0);
                if (pos != id_text.size() || id > 0xFFFFFFFFu) {
                    return yyshm::Protocol::Invalid;
                }
                return static_cast<yyshm::Protocol>(static_cast<std::uint32_t>(id));
            } catch (...) {
                return yyshm::Protocol::Invalid;
            }
        }
        return yyshm::Protocol::Invalid;
    }

    static yyshm::Protocol choose_protocol(const ShmConfig& cfg, yyshm::Protocol custom)
    {
        auto& registry = yyshm::Registry::instance();

        // 0. 注入的自定义实现优先于一切内置协议
        if (custom != yyshm::Protocol::Invalid && registry.provider(custom) != nullptr) {
            return custom;
        }

        // 1. 用户显式指定的优先级
        for (const auto& name : cfg.protocols) {
            const auto p = protocol_from_name(name);
            if (p != yyshm::Protocol::Invalid && registry.provider(p)) {
                return p;
            }
        }

        // 2. 平台默认：win32 / ashmem / qnx-posix / posix 由 protocol.h 统一给出。
        // QnxTypedMem 依赖 BSP 的 typed path，只允许通过 cfg.protocols 显式指定。
        const auto fallback = yyshm::default_platform_protocol();
        if (fallback != yyshm::Protocol::Invalid && registry.provider(fallback)) {
            return fallback;
        }

        // 3. 兜底：其它平台注册了 Posix 实现（如 macOS 自建 provider）
        if (registry.provider(yyshm::Protocol::Posix)) {
            return yyshm::Protocol::Posix;
        }
        return yyshm::Protocol::Invalid;
    }

    ShmConfig cfg_;
    yyshm::Provider* provider_ = nullptr;
    yyshm::Protocol protocol_ = yyshm::Protocol::Invalid;
    yyshm::Protocol custom_protocol_ = yyshm::Protocol::Invalid;
};

}  // namespace

bool ShmStrategy::native_available() noexcept
{
#if defined(ZENOHCXX_ZENOHC) && defined(Z_FEATURE_SHARED_MEMORY) && defined(Z_FEATURE_UNSTABLE_API)
    return true;
#else
    return false;
#endif
}

std::unique_ptr<ShmStrategy> ShmStrategy::create(ShmMode resolved, const ShmConfig& cfg,
                                                 std::string* err)
{
    switch (resolved) {
        case ShmMode::Native:
            if (auto native = make_native_shm_strategy(cfg, err); native) {
                return native;
            }
            // 平台不支持时降级
            return make_external_shm_strategy(cfg, err);
        case ShmMode::External:
            return make_external_shm_strategy(cfg, err);
        case ShmMode::Disabled:
        case ShmMode::Auto:
        default:
            return make_copy_shm_strategy();
    }
}

std::unique_ptr<ShmStrategy> make_external_shm_strategy(const ShmConfig& cfg, std::string* err)
{
    auto strategy = std::make_unique<ExternalShmStrategy>();
    if (!strategy->initialize(cfg, err)) {
        return nullptr;
    }
    return strategy;
}

std::unique_ptr<ShmStrategy> make_copy_shm_strategy()
{
    return std::make_unique<CopyShmStrategy>();
}

}  // namespace yymw
