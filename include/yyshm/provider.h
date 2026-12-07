/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   分配端接口 — 每种共享内存协议一个实现
 * @file    provider.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "yyshm/allocator.h"
#include "yyshm/cache_ops.h"
#include "yyshm/descriptor.h"
#include "yyshm/event_notifier.h"

namespace yyshm {

struct ProviderConfig
{
    Protocol protocol = Protocol::Invalid;

    std::size_t segment_size = 64ull << 20;  ///< 单段大小
    std::size_t max_chunk = 32ull << 20;     ///< 单块上限（默认覆盖 1080p/4K）
    std::size_t alignment = 64;

    AllocatorKind allocator = AllocatorKind::Bump;

    /// 是否启动 fd 通道（Android 必须；Linux/QNX 可选）
    bool enable_fd_channel = false;
    std::string fd_channel_address;

    /// fd 通道是否放开 SO_PEERCRED 的 uid 校验。
    /// 默认 false = 只允许与 provider 同 uid 的进程 attach（安全默认）；
    /// 跨 uid 协作（如 root 发布端 + apk 订阅端）时必须显式打开。
    bool allow_any_peer_uid = false;

    /// 名字前缀（POSIX/QNX）
    std::string name_prefix = "yymw";

    /// 段延迟回收时间，给对端 attach 留窗口
    std::uint32_t retire_grace_ms = 3000;

    /// 池化模式
    bool pooled = false;
    std::size_t pool_slot_size = 8ull << 20;
    std::size_t pool_slot_count = 8;
    std::uint32_t pool_wait_ms = 1000;
    std::uint32_t pool_retire_grace_ms = 200;

    /// 厂商设备节点 / 物理地址基址（Custom）
    std::string device;
    std::uint64_t address_base = 0;
    std::uint64_t event_base = 0;

    /// dmabuf 协议配置：
    ///   - dma_heap_path：dma-heap 堆节点（如 /dev/dma_heap/system），
    ///     空则使用默认 "/dev/dma_heap/system"；
    ///   - accept_external_fd：true 时允许 allocate_from_fd 接管外部
    ///     创建的 dmabuf/gralloc 句柄（Android gralloc 句柄透传形态）。
    std::string dma_heap_path;
    bool accept_external_fd = false;

    CacheOpsPtr cache_ops;
    EventNotifierPtr event_notifier;
};

/************************************************************************
 * @brief   分配端接口 — 每种共享内存协议一个实现
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 生命周期：
 *   init() → allocate()/deallocate() × N → shutdown()
 * allocate() 成功后：
 *   - desc 已填好 magic/version/protocol/segment/offset/length/flags；
 *   - *out_ptr 指向可写载荷（base + header + offset）；
 *   - 段头 refcount 至少为 1（创建者持有）。
 ************************************************************************/
class Provider
{
public:
    virtual ~Provider() = default;

    [[nodiscard]] virtual Protocol protocol() const = 0;
    [[nodiscard]] virtual bool supports_fd_passing() const = 0;
    [[nodiscard]] virtual bool supports_name_attach() const = 0;
    [[nodiscard]] virtual bool is_pooled() const = 0;

    /// 接管外部已创建的原生 fd（如 Android gralloc/AHardwareBuffer 的
    /// native fd、或外部分配的 dmabuf），将其包装为本协议段并注册进
    /// fd 通道。接管后本 Provider 拥有该 fd（负责 close）。
    /// 协议不支持该形态时返回 false。
    virtual bool allocate_from_fd(int fd, std::size_t size, Descriptor& desc, void** out_ptr)
    {
        (void)fd;
        (void)size;
        (void)desc;
        (void)out_ptr;
        return false;
    }

    virtual bool init(const ProviderConfig& cfg, std::string* err) = 0;

    virtual bool allocate(std::size_t size, Descriptor& desc, void** out_ptr) = 0;

    virtual void deallocate(const Descriptor& desc) = 0;

    [[nodiscard]] virtual std::size_t available() const = 0;

    virtual void defragment() {}

    virtual void shutdown() = 0;

    [[nodiscard]] virtual const ProviderConfig& config() const = 0;
};

using ProviderPtr = std::shared_ptr<Provider>;

}  // namespace yyshm
