#include "zenoh_backend.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <zenoh.hxx>

#include "yyshm/registry.h"
#include "zenoh_shm_strategy.h"

namespace yymw {

struct ZenohBackend::Impl
{
    Config config;
    std::unique_ptr<zenoh::Session> session;
    std::unique_ptr<ShmStrategy> shm;
    ShmMode effective_mode = ShmMode::Disabled;
    std::atomic<int> ref_count{0};
    bool initialized = false;
    mutable std::mutex mutex;
};

ZenohBackend::ZenohBackend(const Config& config)
    : pimpl_(std::make_unique<Impl>())
{
    pimpl_->config = config;
}

ZenohBackend::~ZenohBackend()
{
    try {
        shutdown();
    } catch (...) {
    }
}

bool ZenohBackend::initialize()
{
    std::lock_guard<std::mutex> lk(pimpl_->mutex);
    if (pimpl_->initialized) {
        return true;
    }

    try {
        zenoh::Config zc = zenoh::Config::create_default();

#if defined(ZENOHCXX_ZENOHPICO)
        // pico 默认 client，无 router 时必须 peer 或显式 connect/listen
        // 关键：pico 纯 peer mode（无 listen/connect）会只 scouting 不 listen,
        // 第一个起来的 peer 会因为 scouting 无对端而报 -87 SCOUT_NO_RESULTS.
        // 所以 peer_mode 但没有显式 listen 时, 自动补默认 listen 让首个 peer 能起来等待.
        if (pimpl_->config.peer_mode || !pimpl_->config.listen_endpoint.empty()) {
            zc.insert(Z_CONFIG_MODE_KEY, Z_CONFIG_MODE_PEER);
            if (pimpl_->config.listen_endpoint.empty() && pimpl_->config.connect_endpoint.empty()) {
                zc.insert(Z_CONFIG_LISTEN_KEY, "tcp/0.0.0.0:7447");
            }
        }
        if (!pimpl_->config.connect_endpoint.empty()) {
            zc.insert(Z_CONFIG_CONNECT_KEY, pimpl_->config.connect_endpoint.c_str());
        }
        if (!pimpl_->config.listen_endpoint.empty()) {
            zc.insert(Z_CONFIG_LISTEN_KEY, pimpl_->config.listen_endpoint.c_str());
        }
#elif defined(ZENOHCXX_ZENOHC)
        // mode: peer (listen 或显式 peer_mode) / client (只有 connect) / 默认
        if (pimpl_->config.peer_mode || !pimpl_->config.listen_endpoint.empty()) {
            zc.insert_json5("mode", "\"peer\"");
        } else if (!pimpl_->config.connect_endpoint.empty()) {
            zc.insert_json5("mode", "\"client\"");
        }
        if (!pimpl_->config.connect_endpoint.empty()) {
            zc.insert_json5("connect/endpoints", "[\"" + pimpl_->config.connect_endpoint + "\"]");
        }
        if (!pimpl_->config.listen_endpoint.empty()) {
            zc.insert_json5("listen/endpoints", "[\"" + pimpl_->config.listen_endpoint + "\"]");
        }
        if (!pimpl_->config.multicast_interface.empty()) {
            zc.insert_json5("scouting/multicast/interface",
                            "\"" + pimpl_->config.multicast_interface + "\"");
        }
#endif

        pimpl_->session = std::make_unique<zenoh::Session>(zenoh::Session::open(std::move(zc)));

        // 解析 SHM 模式；注入了自定义共享内存实现时强制 External
        ShmMode resolved = pimpl_->config.shm.mode;
        if (pimpl_->config.shm.custom_provider) {
            resolved = ShmMode::External;
        } else if (resolved == ShmMode::Auto) {
            resolved = ShmStrategy::native_available() ? ShmMode::Native : ShmMode::External;
        }
        if (resolved == ShmMode::Native &&
            (!pimpl_->config.shm.allow_native || !ShmStrategy::native_available())) {
            resolved = ShmMode::External;
        }

        pimpl_->effective_mode = resolved;
        if (resolved != ShmMode::Disabled) {
            std::string err;
            pimpl_->shm = ShmStrategy::create(resolved, pimpl_->config.shm, &err);
            if (!pimpl_->shm) {
                pimpl_->shm = make_copy_shm_strategy();
                pimpl_->effective_mode = ShmMode::Disabled;
            } else {
                pimpl_->effective_mode = pimpl_->shm->mode();
            }
        }

        pimpl_->initialized = true;
        return true;
    } catch (const zenoh::ZException&) {
        pimpl_->session.reset();
        return false;
    } catch (...) {
        pimpl_->session.reset();
        return false;
    }
}

void ZenohBackend::shutdown()
{
    std::lock_guard<std::mutex> lk(pimpl_->mutex);
    if (pimpl_->shm) {
        pimpl_->shm->shutdown();
        pimpl_->shm.reset();
    }
    pimpl_->session.reset();
    pimpl_->initialized = false;
    pimpl_->ref_count.store(0);
}

bool ZenohBackend::is_initialized() const
{
    std::lock_guard<std::mutex> lk(pimpl_->mutex);
    return pimpl_->initialized && pimpl_->session != nullptr;
}

const Config& ZenohBackend::get_config() const
{
    return pimpl_->config;
}

const char* ZenohBackend::backend_name() const
{
#if defined(ZENOHCXX_ZENOHPICO)
    return "zenohpico";
#else
    return "zenohc";
#endif
}

ShmMode ZenohBackend::effective_shm_mode() const
{
    return pimpl_->effective_mode;
}

yyshm::ShmCapability ZenohBackend::shm_capability() const
{
    yyshm::ShmCapability cap;
    cap.backend = backend_name();
    cap.max_segment = pimpl_->config.shm.segment_size;
    cap.alignment = static_cast<std::uint32_t>(pimpl_->config.shm.alignment);

    if (pimpl_->effective_mode == ShmMode::Native) {
        cap.protocols.add(yyshm::Protocol::ZenohNative);
    } else if (pimpl_->shm) {
        for (auto protocol : yyshm::Registry::instance().protocols()) {
            cap.protocols.add(protocol);
        }
        cap.supports_name_attach = true;
#if defined(__ANDROID__)
        cap.fd_methods.push_back(yyshm::FdMethod::ScmRights);
#endif
    }
    return cap;
}

yyshm::Provider* ZenohBackend::shm_provider()
{
    return pimpl_->shm ? pimpl_->shm->provider() : nullptr;
}

zenoh::Session* ZenohBackend::session()
{
    return pimpl_->session.get();
}

ShmStrategy* ZenohBackend::shm_strategy()
{
    return pimpl_->shm.get();
}

void ZenohBackend::acquire()
{
    pimpl_->ref_count.fetch_add(1, std::memory_order_relaxed);
}

void ZenohBackend::release()
{
    if (pimpl_->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        shutdown();
    }
}

// ======================================================================
// 组件工厂
// ======================================================================

std::unique_ptr<IPublisherBackend> ZenohBackend::create_publisher(const std::string& topic)
{
    auto backend = std::make_unique<ZenohPublisherBackend>();
    if (!backend->initialize(this, topic)) {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<ISubscriberBackend> ZenohBackend::create_subscriber(
    const std::string& topic, Subscriber::MessageHandler handler)
{
    auto backend = std::make_unique<ZenohSubscriberBackend>();
    if (!backend->initialize(this, topic, std::move(handler))) {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<IRpcServerBackend> ZenohBackend::create_rpc_server(
    const std::string& service, std::function<std::string(const std::string&)> handler)
{
    auto backend = std::make_unique<ZenohRpcServerBackend>();
    if (!backend->initialize(this, service, std::move(handler))) {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<IRpcClientBackend> ZenohBackend::create_rpc_client(const std::string& service)
{
    auto backend = std::make_unique<ZenohRpcClientBackend>();
    if (!backend->initialize(this, service)) {
        return nullptr;
    }
    return backend;
}

std::unique_ptr<IBackendManager> create_zenoh_backend(const Config& config)
{
    return std::make_unique<ZenohBackend>(config);
}

}  // namespace yymw
