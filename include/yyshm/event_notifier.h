/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   事件/门铃抽象
 * @file    event_notifier.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <memory>

namespace yyshm {

/************************************************************************
 * @brief   事件/门铃抽象
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 用于跨 OS 定制共享内存（无 fd、无 socket）的同步：
 *   - SoC 门铃寄存器
 *   - 厂商驱动 ioctl
 *   - 共享内存内的 futex / 事件标志
 ************************************************************************/
class EventNotifier
{
public:
    virtual ~EventNotifier() = default;

    /// 触发事件（非阻塞）
    virtual bool signal(std::uint64_t event_id) = 0;

    /// 等待事件，返回 true 表示被触发，false 表示超时/错误
    virtual bool wait(std::uint64_t event_id, std::uint32_t timeout_ms) = 0;

    /// 非阻塞检查
    virtual bool try_wait(std::uint64_t event_id) = 0;
};

/// 默认空实现：不做任何同步，依赖控制面消息本身作为事件
class NoopEventNotifier final : public EventNotifier
{
public:
    bool signal(std::uint64_t) override { return true; }

    bool wait(std::uint64_t, std::uint32_t) override { return true; }

    bool try_wait(std::uint64_t) override { return true; }
};

using EventNotifierPtr = std::shared_ptr<EventNotifier>;

}  // namespace yyshm
