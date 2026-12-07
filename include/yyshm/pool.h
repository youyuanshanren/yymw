/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   池化共享内存
 * @file    pool.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "yyshm/attacher.h"
#include "yyshm/provider.h"
#include "yyshm/refcount.h"
#include "yyshm/segment.h"

namespace yyshm {

inline constexpr std::uint32_t kMaxPoolSlots = 64;

/************************************************************************
 * @brief   池化共享内存
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 布局（inner one-shot 段内部）：
 *   inner ShmHeader (256B)
 *   PoolHeader {
 *       magic/version/header_size
 *       slot_size / slot_count
 *       SlotMeta slots[kMaxPoolSlots]
 *       SlotHolders holders[kMaxPoolSlots]
 *   }
 *   slot 0
 *   slot 1
 *   ...
 * - 每个 slot 有自己的跨进程 refcount / generation / length；
 * - producer allocate 时 CAS refcount 0→1，generation++；
 * - consumer attach 时校验 generation，再 CAS refcount +1，并注册 PID；
 * - producer 侧 deallocate 延迟 retire_grace_ms 后释放自己的引用；
 * - 所有引用归零时 slot 重新可用；
 * - reaper 定期扫描 holders，kill(pid,0) 探活，清理崩溃进程的引用。
 ************************************************************************/
/************************************************************************
 * @brief   每个 slot 的持有者 PID 记录（用于崩溃回收）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 当订阅者 attach 成功后，把自己的 PID 写入对应 slot 的 holders 数组。
 * release 时清除。发布者 reaper 定期扫描：对每个非空 PID 执行
 * kill(pid, 0)，若 ESRCH 则代理 release。
 * 容量 kMaxHolders=16：同一 slot 最多被 16 个进程同时持有（超出时
 * 仍允许 attach 但不记录，退化为依赖 grace timeout 兜底）。
 ************************************************************************/
struct SlotHolders
{
    static constexpr std::uint32_t kMaxHolders = 16;
    static constexpr std::int32_t kEmpty = -1;

    std::atomic<std::int32_t> pids[kMaxHolders];

    /// 注册一个持有者 PID；返回写入的索引，或 -1（已满）
    int register_pid(std::int32_t pid) noexcept
    {
        for (std::uint32_t i = 0; i < kMaxHolders; ++i) {
            std::int32_t expected = kEmpty;
            if (pids[i].compare_exchange_strong(expected, pid, std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    /// 注销一个持有者 PID（移除第一次出现）；返回是否找到
    bool deregister_pid(std::int32_t pid) noexcept
    {
        for (std::uint32_t i = 0; i < kMaxHolders; ++i) {
            std::int32_t expected = pid;
            if (pids[i].compare_exchange_strong(expected, kEmpty, std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    /// 强制清除指定 PID 的所有出现（reaper 用）；返回清除次数
    std::uint32_t force_remove_pid(std::int32_t pid) noexcept
    {
        std::uint32_t removed = 0;
        for (std::uint32_t i = 0; i < kMaxHolders; ++i) {
            std::int32_t expected = pid;
            if (pids[i].compare_exchange_strong(expected, kEmpty, std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                ++removed;
            }
        }
        return removed;
    }

    void reset() noexcept
    {
        for (std::uint32_t i = 0; i < kMaxHolders; ++i) {
            pids[i].store(kEmpty, std::memory_order_relaxed);
        }
    }
};

struct SlotMeta
{
    std::atomic<std::uint32_t> refcount{0};
    std::atomic<std::uint32_t> state{0};  ///< 0 free / 1 active
    std::atomic<std::uint64_t> generation{0};
    std::atomic<std::uint64_t> length{0};
};

struct alignas(64) PoolHeader
{
    static constexpr std::uint32_t kMagic = 0x5A504F4Fu;  // "ZPOO"
    static constexpr std::uint16_t kVersion = 2;          // v2: 增加 holders 崩溃回收

    std::uint32_t magic = kMagic;
    std::uint16_t version = kVersion;
    std::uint16_t header_size = 0;  ///< sizeof(PoolHeader)
    std::uint64_t slot_size = 0;
    std::uint32_t slot_count = 0;
    std::uint32_t reserved = 0;

    SlotMeta slots[kMaxPoolSlots];
    SlotHolders holders[kMaxPoolSlots];  ///< 与 slots 平行：记录每个 slot 的持有者 PID
};

static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "pool slot refcount must be lock-free");
static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "pool slot generation must be lock-free");
static_assert(std::atomic<std::int32_t>::is_always_lock_free,
              "pool slot holder pids must be lock-free");

inline std::size_t pool_total_size(std::size_t slot_size, std::uint32_t slot_count) noexcept
{
    return sizeof(PoolHeader) + slot_size * slot_count;
}

bool init_pool_header(PoolHeader* header, std::size_t slot_size, std::uint32_t slot_count,
                      std::string* err);

bool validate_pool_header(const PoolHeader* header, std::string* err);

/************************************************************************
 * @brief   池化 Provider — 包装平台 one-shot Provider
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * init() 只保存配置，真正的池段在首次 allocate() 时创建（lazy），
 * 因此纯订阅进程不会白白分配一个大段。
 * slot 大小：cfg.pool_slot_size 显式配置优先；为 0 时按首次 allocate
 * 的帧大小向上取整（64B 对齐）自动决定。
 ************************************************************************/
class PooledProvider final : public Provider
{
public:
    explicit PooledProvider(ProviderPtr inner);
    ~PooledProvider() override;

    [[nodiscard]] Protocol protocol() const override;
    [[nodiscard]] bool supports_fd_passing() const override;
    [[nodiscard]] bool supports_name_attach() const override;

    [[nodiscard]] bool is_pooled() const override { return true; }

    bool init(const ProviderConfig& cfg, std::string* err) override;
    bool allocate(std::size_t size, Descriptor& desc, void** out_ptr) override;
    void deallocate(const Descriptor& desc) override;

    [[nodiscard]] std::size_t available() const override;

    void defragment() override {}

    void shutdown() override;

    [[nodiscard]] const ProviderConfig& config() const override { return cfg_; }

private:
    struct Retired
    {
        std::uint32_t slot = 0;
        std::uint64_t generation = 0;
        std::chrono::steady_clock::time_point due;
    };

    bool ensure_pool(std::size_t size_hint, std::string* err);
    int acquire_slot();
    void collect();
    void reap_dead_holders();
    void start_reaper();

    ProviderPtr inner_;
    ProviderConfig cfg_;

    mutable std::mutex pool_mutex_;
    bool pool_ready_ = false;
    Descriptor pool_desc_{};
    PoolHeader* header_ = nullptr;
    std::uint8_t* pool_data_ = nullptr;
    std::size_t pool_size_ = 0;

    std::mutex retired_mutex_;
    std::vector<Retired> retired_;

    std::atomic<bool> reaper_stop_{false};
    std::thread reaper_;
};

/************************************************************************
 * @brief   池化 Attacher — 按池段缓存映射，按 slot 做引用计数
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class PooledAttacher final : public Attacher
{
public:
    explicit PooledAttacher(AttacherPtr inner);
    ~PooledAttacher() override;

    [[nodiscard]] Protocol protocol() const override;
    [[nodiscard]] bool can_attach(const Descriptor& desc) const override;
    SegmentPtr attach(const Descriptor& desc, const AttachOptions& opts, std::string* err) override;

private:
    struct PoolMapping
    {
        SegmentPtr mapping;
        PoolHeader* header = nullptr;
        std::uint8_t* pool_data = nullptr;
    };

    AttacherPtr inner_;

    std::mutex mutex_;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, PoolMapping> cache_;
};

}  // namespace yyshm
