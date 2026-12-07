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
    static constexpr std::int32_t kEmpty       = -1;

    std::atomic<std::int32_t> pids[ kMaxHolders ];

    /************************************************************************
     * @brief   注册一个持有者 PID
     * @param   pid 要注册的持有者进程 PID
     * @return  写入的槽位索引，数组已满时返回 -1
     * **********************************************************************
     * @remarks
     * 通过 CAS 在 pids 数组中占用一个空位（kEmpty）
     * 同一 slot 最多记录 kMaxHolders 个持有者，超出时不再记录
     ************************************************************************/
    int register_pid( std::int32_t pid ) noexcept
    {
        for ( std::uint32_t i = 0; i < kMaxHolders; ++i )
        {
            std::int32_t expected = kEmpty;
            if ( pids[ i ].compare_exchange_strong(
                     expected,
                     pid,
                     std::memory_order_acq_rel,
                     std::memory_order_relaxed ) )
            {
                return static_cast<int>( i );
            }
        }
        return -1;
    }

    /************************************************************************
     * @brief   注销一个持有者 PID，移除其第一次出现
     * @param   pid 要注销的持有者进程 PID
     * @return  是否找到并清除了该 PID
     * **********************************************************************
     * @remarks
     * 通过 CAS 将第一个匹配的槽位重置为 kEmpty
     ************************************************************************/
    bool deregister_pid( std::int32_t pid ) noexcept
    {
        for ( std::uint32_t i = 0; i < kMaxHolders; ++i )
        {
            std::int32_t expected = pid;
            if ( pids[ i ].compare_exchange_strong(
                     expected,
                     kEmpty,
                     std::memory_order_acq_rel,
                     std::memory_order_relaxed ) )
            {
                return true;
            }
        }
        return false;
    }

    /************************************************************************
     * @brief   强制清除指定 PID 的所有出现，供 reaper 使用
     * @param   pid 要清除的持有者进程 PID
     * @return  被清除的槽位数量
     * **********************************************************************
     * @remarks
     * 遍历全部槽位，将每个匹配的 PID 通过 CAS 重置为 kEmpty
     ************************************************************************/
    std::uint32_t force_remove_pid( std::int32_t pid ) noexcept
    {
        std::uint32_t removed = 0;
        for ( std::uint32_t i = 0; i < kMaxHolders; ++i )
        {
            std::int32_t expected = pid;
            if ( pids[ i ].compare_exchange_strong(
                     expected,
                     kEmpty,
                     std::memory_order_acq_rel,
                     std::memory_order_relaxed ) )
            {
                ++removed;
            }
        }
        return removed;
    }

    /************************************************************************
     * @brief   清空所有持有者 PID 槽位，将其重置为 kEmpty
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void reset() noexcept
    {
        for ( std::uint32_t i = 0; i < kMaxHolders; ++i )
        {
            pids[ i ].store( kEmpty, std::memory_order_relaxed );
        }
    }
};

struct SlotMeta
{
    std::atomic<std::uint32_t> refcount { 0 };
    std::atomic<std::uint32_t> state { 0 };  ///< 0 free / 1 active
    std::atomic<std::uint64_t> generation { 0 };
    std::atomic<std::uint64_t> length { 0 };
};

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
struct alignas( 64 ) PoolHeader
{
    static constexpr std::uint32_t kMagic   = 0x5A504F4Fu;  // "ZPOO"
    static constexpr std::uint16_t kVersion = 2;  // v2: 增加 holders 崩溃回收

    std::uint32_t magic       = kMagic;
    std::uint16_t version     = kVersion;
    std::uint16_t header_size = 0;  ///< sizeof(PoolHeader)
    std::uint64_t slot_size   = 0;
    std::uint32_t slot_count  = 0;
    std::uint32_t reserved    = 0;

    SlotMeta slots[ kMaxPoolSlots ];
    SlotHolders holders[ kMaxPoolSlots ];  ///< 与 slots 平行：记录每个 slot
                                           ///< 的持有者 PID
};

static_assert( std::atomic<std::uint32_t>::is_always_lock_free,
               "pool slot refcount must be lock-free" );
static_assert( std::atomic<std::uint64_t>::is_always_lock_free,
               "pool slot generation must be lock-free" );
static_assert( std::atomic<std::int32_t>::is_always_lock_free,
               "pool slot holder pids must be lock-free" );

/************************************************************************
 * @brief   计算池段所需的总字节数
 * @param   slot_size 单个 slot 的字节大小
 * @param   slot_count slot 的数量
 * @return  总大小，即 PoolHeader 大小加上所有 slot 数据区之和
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::size_t pool_total_size( std::size_t slot_size,
                                    std::uint32_t slot_count ) noexcept
{
    return sizeof( PoolHeader ) + slot_size * slot_count;
}

/************************************************************************
 * @brief   初始化池头，设置魔法数、版本、slot 配置并清零各 slot 元数据
 * @param   header 待初始化的池头指针
 * @param   slot_size 单个 slot 的字节大小
 * @param   slot_count slot 数量，不得超过 kMaxPoolSlots
 * @param   err 失败时写入错误信息的字符串，可为空
 * @return  布局参数合法且初始化成功时返回 true
 * **********************************************************************
 * @remarks
 * 使用 placement new 构造 PoolHeader，并重置各 slot 的 refcount、state
 * generation、length 与 holders
 * header 为空、slot_size 或 slot_count 为 0、slot_count 超过 kMaxPoolSlots
 * 时返回 false
 ************************************************************************/
bool init_pool_header( PoolHeader* header,
                       std::size_t slot_size,
                       std::uint32_t slot_count,
                       std::string* err );

/************************************************************************
 * @brief   校验池头的魔法数、版本、尺寸与 slot 配置是否合法
 * @param   header 待校验的池头指针
 * @param   err 失败时写入错误信息的字符串，可为空
 * @return  池头合法时返回 true
 * **********************************************************************
 * @remarks
 * 检查 magic、version、header_size 以及 slot_size 非零、slot_count 在 1 到
 * kMaxPoolSlots 之间
 * header 为空或任一检查不通过时返回 false
 ************************************************************************/
bool validate_pool_header( const PoolHeader* header, std::string* err );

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
    /************************************************************************
     * @brief   构造池化 Provider，持有传入的内层 one-shot Provider
     * @param   inner 被包装的内层 Provider
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit PooledProvider( ProviderPtr inner );

    /************************************************************************
     * @brief   销毁池化 Provider，停止 reaper 并释放池段
     * **********************************************************************
     * @remarks
     * 析构时调用 shutdown()
     ************************************************************************/
    ~PooledProvider() override;

    /************************************************************************
     * @brief   返回内层 Provider 的协议，内层为空时返回 Invalid
     * @return  该 Provider 使用的协议类型
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] Protocol protocol() const override;

    /************************************************************************
     * @brief   返回内层 Provider 是否支持 fd 传递，内层为空时返回 false
     * @return  内层 Provider 存在且支持 fd 传递时返回 true
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool supports_fd_passing() const override;

    /************************************************************************
     * @brief   返回内层 Provider 是否支持按名字 attach，内层为空时返回 false
     * @return  内层 Provider 存在且支持按名字 attach 时返回 true
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool supports_name_attach() const override;

    /************************************************************************
     * @brief   标识本 Provider 为池化实现，恒返回 true
     * @return  恒为 true
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool is_pooled() const override { return true; }

    /************************************************************************
     * @brief   保存池化配置并校验 slot 数量
     * @param   cfg Provider 配置
     * @param   err 失败时写入错误信息的字符串，可为空
     * @return  配置合法时返回 true
     * **********************************************************************
     * @remarks
     * 只保存配置，真正的池段延迟到首次 allocate 时创建，纯订阅进程不会分配大段
     * slot 大小 cfg.pool_slot_size 为 0 时按首帧大小向上 64 字节对齐自动决定
     * cfg.pool_slot_count 为 0 或超过 kMaxPoolSlots 时返回 false
     ************************************************************************/
    bool init( const ProviderConfig& cfg, std::string* err ) override;

    /************************************************************************
     * @brief   从池中分配一个 slot，填充描述符并返回其数据区指针
     * @param   size 本次分配的载荷字节数
     * @param   desc 输出的描述符，填充池段偏移、长度、slot 索引与代次
     * @param   out_ptr 输出的可写数据区指针
     * @return  分配成功时返回 true
     * **********************************************************************
     * @remarks
     * 首次调用会延迟创建池段；size 为 0、超过 slot 大小或无可用 slot 时返回
     * false 成功时通过 CAS 占用 slot 并递增其 generation
     ************************************************************************/
    bool allocate( std::size_t size,
                   Descriptor& desc,
                   void** out_ptr ) override;

    /************************************************************************
     * @brief   将描述符对应的 slot 放入延迟回收队列，等待宽限期后释放发布者引用
     * @param   desc 待释放的消息描述符
     * **********************************************************************
     * @remarks
     * 按 cfg.pool_retire_grace_ms 延迟释放发布者侧引用，为对端 attach 留出窗口
     * 宽限期满且 slot 的 generation 未变时才递减引用计数，归零时把 slot
     * 标记为空闲
     ************************************************************************/
    void deallocate( const Descriptor& desc ) override;

    /************************************************************************
     * @brief   返回池中当前可用的空闲字节数
     * @return  空闲 slot 数乘以单个 slot 大小；池尚未创建时返回配置的 slot
     * 大小乘以 slot 数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::size_t available() const override;

    /************************************************************************
     * @brief   池化模式下无需整理，为空实现
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void defragment() override {}

    /************************************************************************
     * @brief   停止回收线程与 reaper，清理延迟队列并释放池段
     * **********************************************************************
     * @remarks
     * join reaper 线程、清空 retired 队列，若池已创建则通过内层 Provider
     * 释放池段并重置内部状态
     ************************************************************************/
    void shutdown() override;

    /************************************************************************
     * @brief   返回当前生效的 Provider 配置
     * @return  保存的 ProviderConfig 常量引用
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] const ProviderConfig& config() const override { return cfg_; }

private:
    struct Retired
    {
        std::uint32_t slot       = 0;
        std::uint64_t generation = 0;
        std::chrono::steady_clock::time_point due;
    };

    /************************************************************************
     * @brief   按需延迟创建池段，供首次分配时使用
     * @param   size_hint 用于自动决定 slot 大小的载荷大小提示
     * @param   err 失败时写入错误信息的字符串，可为空
     * @return  池段已就绪时返回 true
     * **********************************************************************
     * @remarks
     * slot 大小取配置值；为 0 时按 size_hint 向上 64 字节对齐决定
     * 池总大小超过内层 Provider 的 max_chunk 或内层分配失败时返回 false
     * 创建成功后初始化池头并启动 reaper 线程
     ************************************************************************/
    bool ensure_pool( std::size_t size_hint, std::string* err );

    /************************************************************************
     * @brief   获取一个空闲 slot，将其引用计数由 0 置为 1
     * @return  获取到的 slot 索引，无可用 slot 或超时时返回 -1
     * **********************************************************************
     * @remarks
     * 在 cfg.pool_wait_ms 时限内轮询各 slot，CAS 成功后置状态为 active、重置
     * holders 并返回索引
     ************************************************************************/
    int acquire_slot();

    /************************************************************************
     * @brief   回收延迟队列中已到期的 slot 引用
     * **********************************************************************
     * @remarks
     * 由 reaper 线程周期性调用
     * 仅当 slot 当前 generation 与入队时一致才递减引用计数，归零时把 slot
     * 标记为空闲
     ************************************************************************/
    void collect();

    /************************************************************************
     * @brief   扫描各 slot 的持有者 PID，代理释放已崩溃进程的引用
     * **********************************************************************
     * @remarks
     * 由 reaper 线程每 50ms 调用，跳过空闲 slot
     * 对每个非空 holder PID 执行 kill(pid, 0)，ESRCH 判定为进程已死
     * 通过 force_remove_pid 清除该 PID 的所有记录，并按清除次数递减 slot
     * 引用计数，归零则标记为空闲
     ************************************************************************/
    void reap_dead_holders();

    /************************************************************************
     * @brief   启动后台 reaper 线程，周期性执行延迟回收与崩溃进程清理
     * **********************************************************************
     * @remarks
     * 若已有线程则先 join，再创建新线程每 50ms 循环调用 collect() 与
     * reap_dead_holders()
     ************************************************************************/
    void start_reaper();

    ProviderPtr inner_;
    ProviderConfig cfg_;

    mutable std::mutex pool_mutex_;
    bool pool_ready_ = false;
    Descriptor pool_desc_ {};
    PoolHeader* header_      = nullptr;
    std::uint8_t* pool_data_ = nullptr;
    std::size_t pool_size_   = 0;

    std::mutex retired_mutex_;
    std::vector<Retired> retired_;

    std::atomic<bool> reaper_stop_ { false };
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
    /************************************************************************
     * @brief   构造池化 Attacher，持有传入的内层 one-shot Attacher
     * @param   inner 被包装的内层 Attacher
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit PooledAttacher( AttacherPtr inner );

    /************************************************************************
     * @brief   销毁池化 Attacher，清空池段映射缓存
     * **********************************************************************
     * @remarks
     * 析构时加锁清空 cache_
     ************************************************************************/
    ~PooledAttacher() override;

    /************************************************************************
     * @brief   返回内层 Attacher 的协议，内层为空时返回 Invalid
     * @return  该 Attacher 使用的协议类型
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] Protocol protocol() const override;

    /************************************************************************
     * @brief   判断内层 Attacher 是否接受该描述符
     * @param   desc 待判断的消息描述符
     * @return  内层 Attacher 存在且可 attach 该描述符时返回 true
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override;

    /************************************************************************
     * @brief   按描述符将消息对应的池 slot 映射为 Segment
     * @param   desc 消息描述符
     * @param   opts attach 选项
     * @param   err 失败时写入错误信息的字符串，可为空
     * @return  成功时返回对应 slot 的 SegmentPtr，失败时返回 nullptr
     * **********************************************************************
     * @remarks
     * 按段标识与 generation 缓存池段映射，避免重复映射
     * 校验池头以及 slot 的索引、长度、偏移和 generation 后 CAS 递增引用计数
     * 登记本进程 PID 到 holders，以便发布端 reaper 崩溃回收
     ************************************************************************/
    SegmentPtr attach( const Descriptor& desc,
                       const AttachOptions& opts,
                       std::string* err ) override;

private:
    struct PoolMapping
    {
        SegmentPtr mapping;
        PoolHeader* header      = nullptr;
        std::uint8_t* pool_data = nullptr;
    };

    AttacherPtr inner_;

    std::mutex mutex_;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>,
             PoolMapping>
        cache_;
};

}  // namespace yyshm
