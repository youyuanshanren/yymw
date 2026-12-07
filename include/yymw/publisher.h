/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   发布者
 * @file    publisher.h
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
#include <memory>
#include <string>

#include "yymw/config.h"
#include "yymw/export.h"
#include "yymw/shm_buffer.h"

namespace yymw {

class IPublisherBackend;
class Middleware;

/************************************************************************
 * @brief   发布者
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 拷贝发布：publish(data, size) / publish(string)
 * 零拷贝发布：borrow(size) 写入后 publish(ShmBuffer&&)
 * 拷贝发布路径上的大消息（超过 Config.chunked.threshold）会自动分块：
 * 发布端切成 chunk_size 的小块（每块一条普通 put，规避 zenoh-pico
 * Z_BATCH_UNICAST_SIZE=2048 的大载荷静默丢失），接收端 Subscriber
 * 自动重组，对业务透明。SHM 路径不受影响。
 ************************************************************************/
class YYMW_API Publisher
{
public:
    ~Publisher();

    Publisher(const Publisher&) = delete;
    Publisher& operator=(const Publisher&) = delete;
    Publisher(Publisher&&) noexcept;
    Publisher& operator=(Publisher&&) noexcept;

    /// 拷贝发布（超过分块阈值时自动分块）
    bool publish(const void* data, std::size_t size);

    /// 拷贝发布（字符串便捷重载）
    bool publish(const std::string& data);

    /************************************************************************
     * @brief   借出一片可写缓冲区
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     * 达到 shm.threshold 且 provider 可用时返回共享内存块；
     * 否则返回堆缓冲区（is_shm()==false），调用方式不变。
     ************************************************************************/
    [[nodiscard]] ShmBuffer borrow(std::size_t size);

    /// 零拷贝发送；所有权转移。堆缓冲大消息自动分块。
    bool publish(ShmBuffer&& buffer);

    void shutdown();

    [[nodiscard]] bool is_initialized() const;

    // ------------------------------------------------------------------
    // 统计（诊断用）
    // ------------------------------------------------------------------
    [[nodiscard]] std::uint64_t published_count() const;
    [[nodiscard]] std::uint64_t shm_published_count() const;
    [[nodiscard]] std::uint64_t alloc_failures() const;

    /// 自动分块统计：已发布的完整帧数（仅自动分块路径）
    [[nodiscard]] std::uint64_t chunked_frames_published() const;

    /// 自动分块统计：已发布的分块数
    [[nodiscard]] std::uint64_t chunked_chunks_published() const;

    /// 自动分块统计：分块发送失败次数
    [[nodiscard]] std::uint64_t chunked_failures() const;

private:
    friend class Middleware;
    explicit Publisher(std::unique_ptr<IPublisherBackend> backend, const ChunkedConfig& chunked);

    /// 自动分块发送：把整帧切成带 48 字节头的普通拷贝消息逐条发布
    bool publish_chunked(const void* data, std::size_t size);

    std::unique_ptr<IPublisherBackend> impl_;

    // 自动分块配置与状态
    bool chunked_enabled_ = false;
    std::size_t chunked_threshold_ = 0;
    std::size_t chunk_size_ = 1400;
    std::atomic<std::uint64_t> chunked_frame_id_{1};
    std::atomic<std::uint64_t> chunked_frames_{0};
    std::atomic<std::uint64_t> chunked_chunks_{0};
    std::atomic<std::uint64_t> chunked_failures_{0};
};

}  // namespace yymw
