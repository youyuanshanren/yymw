/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   跨 OS / 非一致性互连的 cache 维护
 * @file    cache_ops.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstddef>
#include <memory>

namespace yyshm {

/************************************************************************
 * @brief   跨 OS / 非一致性互连的 cache 维护
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 同一 OS 内的多进程共享内存由硬件保证一致性，默认使用 NoopCacheOps。
 * 同一 SoC 的 Android+Linux 定制共享内存若互连非一致性，必须由厂商
 * 提供 flush/invalidate 实现。
 ************************************************************************/
class CacheOps
{
public:
    virtual ~CacheOps() = default;

    [[nodiscard]] virtual bool enabled() const = 0;

    /// 发布端写完数据后调用
    virtual void flush(const void* addr, std::size_t len) = 0;

    /// 订阅端读取前调用
    virtual void invalidate(void* addr, std::size_t len) = 0;
};

class NoopCacheOps final : public CacheOps
{
public:
    [[nodiscard]] bool enabled() const override { return false; }

    void flush(const void*, std::size_t) override {}

    void invalidate(void*, std::size_t) override {}
};

using CacheOpsPtr = std::shared_ptr<CacheOps>;

}  // namespace yyshm
