/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   段内分配器
 * @file    allocator.h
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
#include "yyshm/refcount.h"

namespace yyshm {

enum class AllocatorKind : std::uint8_t {
    Bump = 0,      ///< 单调分配，live_bytes 归零时整体回绕
    FreeList = 1,  ///< 固定档位空闲链表，可回收
};

struct AllocResult
{
    bool ok = false;
    std::uint64_t offset = 0;  ///< 相对数据区
    std::uint32_t chunk_index = kInvalidChunk;
    std::size_t capacity = 0;  ///< 实际可用容量
};

/************************************************************************
 * @brief   段内分配器
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 只操作段头与数据区，不依赖进程堆；所有偏移相对数据区起点。
 * 实现必须保证多进程并发安全（仅使用 lock-free 原子）。
 ************************************************************************/
class Allocator
{
public:
    virtual ~Allocator() = default;

    virtual bool init(ShmHeader* header, void* data_area, std::size_t data_size) = 0;

    virtual AllocResult allocate(std::size_t size, std::size_t alignment = 64) = 0;

    virtual void deallocate(std::uint64_t offset, std::uint32_t chunk_index) = 0;

    [[nodiscard]] virtual std::size_t available() const = 0;
    [[nodiscard]] virtual std::size_t live_bytes() const = 0;

    /// 所有块均已释放时整体回绕（generation++）
    virtual bool reset() = 0;
};

std::unique_ptr<Allocator> make_allocator(AllocatorKind kind);

/// 默认档位（FreeListAllocator 使用）
inline constexpr std::size_t kSizeClasses[] = {
    64, 256, 1024, 4096, 16384, 65536, 262144, 1048576, 4194304,
};

inline constexpr std::size_t kSizeClassCount = sizeof(kSizeClasses) / sizeof(kSizeClasses[0]);

}  // namespace yyshm
