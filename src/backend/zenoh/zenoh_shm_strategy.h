#pragma once

#include <memory>
#include <string>

#include "yymw/config.h"
#include "yymw/message.h"
#include "yymw/shm_buffer.h"

namespace yyshm {
class Provider;
}

namespace yymw {

/************************************************************************
 * @brief SHM 策略 — 隔离 Native / External / Disabled 三种实现
 *
 * 由 ZenohBackend 在 initialize() 时按 cfg.shm.mode 创建：
 *   Native   : 仅 ZENOHCXX_ZENOHC && Z_FEATURE_SHARED_MEMORY
 *   External : 任意平台（pico / zenohc 强制）
 *   Disabled : 只走拷贝
 ************************************************************************/
class ShmStrategy
{
public:
    virtual ~ShmStrategy() = default;

    [[nodiscard]] virtual ShmMode mode() const = 0;
    [[nodiscard]] virtual bool is_native() const = 0;

    virtual bool initialize( const ShmConfig& cfg, std::string* err ) = 0;

    /// 分配一个可写缓冲；失败时返回 false，由调用方回退到堆
    virtual bool allocate( std::size_t size,
                           ShmBuffer& out,
                           std::string* err ) = 0;

    /// External 模式返回自研 Provider；Native/Disabled 返回 nullptr
    [[nodiscard]] virtual yyshm::Provider* provider() const { return nullptr; }

    virtual void shutdown() = 0;

    /// 平台/编译期能力
    static bool native_available() noexcept;

    /// 按模式创建策略；resolved 不能是 Auto
    static std::unique_ptr<ShmStrategy> create( ShmMode resolved,
                                                const ShmConfig& cfg,
                                                std::string* err );
};

// 各策略工厂（实现分布在不同 .cpp，便于按平台裁剪）
std::unique_ptr<ShmStrategy> make_native_shm_strategy( const ShmConfig& cfg,
                                                       std::string* err );
std::unique_ptr<ShmStrategy> make_external_shm_strategy( const ShmConfig& cfg,
                                                         std::string* err );
std::unique_ptr<ShmStrategy> make_copy_shm_strategy();

}  // namespace yymw
