/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   可写缓冲区 — borrow() 借出，publish() 转移所有权
 * @file    shm_buffer.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "yymw/export.h"
#include "yyshm/protocol.h"

namespace yyshm {
class Provider;
struct Descriptor;
}  // namespace yyshm

namespace yymw {

namespace detail {
struct ShmBufferAccess;
}

/************************************************************************
 * @brief   可写缓冲区 — borrow() 借出，publish() 转移所有权
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 两种来源：
 *   - 共享内存（is_shm() == true）：数据直接写在段内，publish 后零拷贝发送；
 *   - 堆内存（is_shm() == false）：provider 不可用或未达阈值时的兜底。
 * 使用：
 *   auto buf = pub->borrow(1 << 20);
 *   std::memcpy(buf.data(), src, buf.size());
 *   pub->publish(std::move(buf));
 * 注意：
 *   - move-only；
 *   - publish(std::move(buf)) 之后不可再访问 buf；
 *   - ShmBuffer 析构时，未发送的块自动归还。
 ************************************************************************/
class YYMW_API ShmBuffer
{
public:
    ShmBuffer();
    ~ShmBuffer();

    ShmBuffer(const ShmBuffer&) = delete;
    ShmBuffer& operator=(const ShmBuffer&) = delete;
    ShmBuffer(ShmBuffer&&) noexcept;
    ShmBuffer& operator=(ShmBuffer&&) noexcept;

    [[nodiscard]] bool valid() const;

    [[nodiscard]] void* data();
    [[nodiscard]] const void* data() const;

    [[nodiscard]] std::size_t size() const;

    [[nodiscard]] bool is_shm() const;

    [[nodiscard]] yyshm::Protocol protocol() const;

    /// 主动归还（publish 之后不需要调用）
    void release();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    explicit ShmBuffer(std::unique_ptr<Impl> impl);

    friend struct detail::ShmBufferAccess;
    friend class Publisher;
};

namespace detail {

/// 内部构造/拆解入口，供 Publisher 与 zenoh 后端使用
struct YYMW_API ShmBufferAccess
{
    static ShmBuffer make_heap(std::size_t size);

    static ShmBuffer make_shm(yyshm::Provider& provider, std::size_t size, std::string* err);

    /// Native 模式：包装 zenoh::ZShmMut（类型擦除为 shared_ptr<void>）
    static ShmBuffer make_native(std::size_t size, void* data, std::shared_ptr<void> owner,
                                 std::function<void()> release_fn);

    /// 取出底层段与偏移（不转移所有权，仅用于发送时构造描述符）
    static bool inspect(const ShmBuffer& buf, yyshm::Descriptor* out_desc, void** out_data,
                        std::size_t* out_len);

    /// Native 模式下返回底层 ZShmMut*；其他模式返回 nullptr
    static void* native_handle(const ShmBuffer& buf);
};

}  // namespace detail

}  // namespace yymw
