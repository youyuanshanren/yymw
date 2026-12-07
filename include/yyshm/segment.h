/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   已映射的共享内存段（数据面句柄）
 * @file    segment.h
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

#include "yyshm/descriptor.h"

namespace yyshm {

class Segment;

using SegmentPtr = std::shared_ptr<Segment>;

/************************************************************************
 * @brief   已映射的共享内存段（数据面句柄）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 生命周期：
 *   - attach 成功后引用计数已 +1；
 *   - SegmentPtr 析构时自动 release；
 *   - 也可显式调用 release()（重复调用安全）。
 * 线程安全：data()/size() 只读，可在多线程并发访问；
 *           release() 只应由持有最后一个引用的线程调用（交由
 *           shared_ptr 管理即可）。
 ************************************************************************/
class Segment
{
public:
    virtual ~Segment() = default;

    /// 该段对应的描述符
    [[nodiscard]] virtual const Descriptor& descriptor() const = 0;

    /// 段基址（含段头）
    [[nodiscard]] virtual void* base() = 0;
    [[nodiscard]] virtual const void* base() const = 0;

    /// 有效载荷起始地址（已按 desc.offset 偏移）
    [[nodiscard]] virtual void* data() = 0;
    [[nodiscard]] virtual const void* data() const = 0;

    /// 有效载荷长度
    [[nodiscard]] virtual std::size_t size() const = 0;

    /// 整个段大小
    [[nodiscard]] virtual std::size_t segment_size() const = 0;

    [[nodiscard]] virtual bool writable() const = 0;
    [[nodiscard]] virtual Protocol protocol() const = 0;
    [[nodiscard]] virtual std::uint64_t generation() const = 0;

    /// 该段对应的原生 fd（dmabuf/memfd/ashmem 等）；-1 表示无
    /// （dmabuf 场景下调用方可取该 fd 直接交 Vulkan/EGL/V4L2 零拷贝）
    [[nodiscard]] virtual int native_fd() const { return -1; }

    /// 增加引用计数（跨进程）
    virtual void retain() = 0;

    /// 减少引用计数；归零时可能触发段回收
    virtual void release() = 0;

    /// 当前消息所持引用的计数（诊断用；池化模式返回 slot refcount）
    [[nodiscard]] virtual std::uint64_t refcount() const = 0;
};

}  // namespace yyshm
