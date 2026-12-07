/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   订阅者
 * @file    subscriber.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "yymw/chunk_reassembler.h"
#include "yymw/config.h"
#include "yymw/export.h"
#include "yymw/message.h"

namespace yymw {

class ISubscriberBackend;
class Middleware;

/************************************************************************
 * @brief   订阅者
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 支持两种回调：
 *   - MessageHandler：推荐，可判断 is_shm() 并零拷贝持有段；
 *   - LegacyHandler：兼容 libmw 旧签名，内部会拷贝一份。
 * 自动重组：Config.chunked.enabled（默认开）时，收到分块消息
 * （chunked::Header）会按 frame_id 重组，收齐后以完整帧回调；
 * 普通消息与重组后的完整帧直接透传。业务无需感知分块。
 ************************************************************************/
class YYMW_API Subscriber
{
public:
    using MessageHandler = std::function<void(const Message&)>;

    using LegacyHandler = std::function<void(const std::uint8_t*, std::size_t, const std::string&)>;

    ~Subscriber();

    Subscriber(const Subscriber&) = delete;
    Subscriber& operator=(const Subscriber&) = delete;
    Subscriber(Subscriber&&) noexcept;
    Subscriber& operator=(Subscriber&&) noexcept;

    void shutdown();

    [[nodiscard]] bool is_initialized() const;

    // ------------------------------------------------------------------
    // 统计
    // ------------------------------------------------------------------
    /// 后端收到的消息数；自动分块开启时计的是分块数（帧数见 chunked_frames）
    [[nodiscard]] std::uint64_t received_count() const;

    [[nodiscard]] std::uint64_t shm_received_count() const;

    [[nodiscard]] std::uint64_t attach_failures() const;

    [[nodiscard]] std::uint64_t duplicate_dropped() const;

    /// 自动重组统计：已重组完成的完整帧数
    [[nodiscard]] std::uint64_t chunked_frames() const;

    /// 自动重组统计：已消费的分块数
    [[nodiscard]] std::uint64_t chunked_chunks() const;

    /// 自动重组统计：超时/淘汰丢弃的整帧数
    [[nodiscard]] std::uint64_t chunked_dropped_frames() const;

    /// 自动重组统计：头部校验失败的块数
    [[nodiscard]] std::uint64_t chunked_malformed_chunks() const;

private:
    friend class Middleware;

    /// backend 由 Middleware 通过 set_backend 注入（构造顺序保证：
    /// 先有本对象的重组回调，再创建后端并绑定）
    Subscriber(const ChunkedConfig& chunked, MessageHandler handler);

    void set_backend(std::unique_ptr<ISubscriberBackend> backend);

    /// 后端回调入口（由 Middleware 绑定时注入的 lambda 调用）
    void on_backend_message(const Message& msg);

    std::unique_ptr<ISubscriberBackend> impl_;
    MessageHandler handler_;
    std::unique_ptr<ChunkReassembler> reassembler_;  // 指针持有：mutex 成员不可移动
    bool chunked_enabled_ = false;

    std::atomic<std::uint64_t> chunked_frames_{0};
    std::atomic<std::uint64_t> chunked_chunks_{0};
};

}  // namespace yymw
