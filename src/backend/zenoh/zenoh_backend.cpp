#include "zenoh_backend.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
        // session open；connect 方对端未就绪时退避重试，支持任意启动顺序。
        // listen 方 open 失败（端口占用等）保持原错误路径不重试。
        // 注意：zenoh-pico 端 z_open 失败后存在进程内状态污染（实测同一进程
        // 后续 open 持续失败甚至阻塞），进程内重试无效——pico 端 retry_ms=0
        // 快失败，由集成方进程级重启或「监听方先起」的部署约定兜底。
        const bool is_connector = !pimpl_->config.connect_endpoint.empty();
#if defined(ZENOHCXX_ZENOHPICO)
        const std::uint32_t retry_ms = 0;
#else
        // connector 按配置重试（对端未就绪）；listen 侧同样重试——zenohc 实测存在
        // 间歇性 Z_ENETWORK(-4)（组播 scouting 等瞬态网络错误，可持续数分钟），
        // 不重试会随机初始化失败。两侧统一用 connect_retry_ms 窗口，语义一致；
        // 端口真被占用时表现为该窗口后失败（默认 30s）。
        const std::uint32_t retry_ms = pimpl_->config.connect_retry_ms;
#endif
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
        std::uint32_t attempts = 0;

        while (true) {
            try {
                // 每次重试重建 Config（不依赖 Config 拷贝语义）
                zenoh::Config zc = zenoh::Config::create_default();

#if defined(ZENOHCXX_ZENOHPICO)
                // pico 默认 client，无 router 时必须 peer 或显式 connect/listen
                // 关键：pico 纯 peer mode（无 listen/connect）会只 scouting 不 listen,
                // 第一个起来的 peer 会因为 scouting 无对端而报 -87 SCOUT_NO_RESULTS.
                // 所以 peer_mode 但没有显式 listen 时, 自动补默认 listen 让首个 peer 能起来等待.
                // 补丁端口可配置（Config.peer_listen_port），默认 0 = 随机端口，
                // 避免硬编码 7447 与同机服务（如 xms_service）冲突。
                if (pimpl_->config.peer_mode || !pimpl_->config.listen_endpoint.empty()) {
                    zc.insert(Z_CONFIG_MODE_KEY, Z_CONFIG_MODE_PEER);
                    if (pimpl_->config.listen_endpoint.empty() &&
                        pimpl_->config.connect_endpoint.empty()) {
                        const std::string peer_ep =
                            "tcp/0.0.0.0:" + std::to_string(pimpl_->config.peer_listen_port);
                        zc.insert(Z_CONFIG_LISTEN_KEY, peer_ep.c_str());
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
                    zc.insert_json5("connect/endpoints",
                                    "[\"" + pimpl_->config.connect_endpoint + "\"]");
                }
                if (!pimpl_->config.listen_endpoint.empty()) {
                    zc.insert_json5("listen/endpoints",
                                    "[\"" + pimpl_->config.listen_endpoint + "\"]");
                }
                if (!pimpl_->config.multicast_interface.empty()) {
                    zc.insert_json5("scouting/multicast/interface",
                                    "\"" + pimpl_->config.multicast_interface + "\"");
                }
#endif

                pimpl_->session =
                    std::make_unique<zenoh::Session>(zenoh::Session::open(std::move(zc)));
                break;  // open 成功
            } catch (const zenoh::ZException&) {
                if (retry_ms == 0 || std::chrono::steady_clock::now() >= deadline) {
                    throw;  // 保持原错误路径（外层 catch 返回 false）
                }
                // 每次失败都打印（pico 单次 open 内部 backoff 约 1.5s 才返回，
                // 静默重试会让集成方误判为卡死）
                std::fprintf(stderr,
                             "[ZenohBackend] session open failed (attempt %u, %s), retrying "
                             "within %u ms window...\n",
                             ++attempts,
                             is_connector ? "connect peer not ready?" : "transient (listen side)",
                             retry_ms);
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        }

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
    } catch (const zenoh::ZException& e) {
#if defined(ZENOHCXX_ZENOHPICO)
        if (!pimpl_->config.connect_endpoint.empty()) {
            // pico 端诊断提示：进程内 open 重试被库状态污染堵死（见 initialize 注释），
            // 明确告知集成方恢复手段。
            std::fprintf(stderr,
                         "[ZenohBackend] pico session open failed: zenoh-pico does not support "
                         "in-process open retry (state polluted after first failure). Start the "
                         "listen side first, or restart this process (supervisor) to recover.\n");
        }
#else
        // zenohc 路径此前静默吞掉异常，集成方只看到 initialize=false 无从排查。
        std::fprintf(stderr, "[ZenohBackend] session open failed: %s\n", e.what());
#endif
        pimpl_->session.reset();
        return false;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[ZenohBackend] session open failed (std::exception): %s\n", e.what());
        pimpl_->session.reset();
        return false;
    } catch (...) {
        std::fprintf(stderr, "[ZenohBackend] session open failed (unknown exception)\n");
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
