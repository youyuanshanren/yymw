#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "yymw/export.h"
#include "yymw/shm_buffer.h"

namespace yymw {

class IPublisherBackend;
class Middleware;

/************************************************************************
 * @brief 发布者
 *
 * 拷贝发布：publish(data, size) / publish(string)
 * 零拷贝发布：borrow(size) 写入后 publish(ShmBuffer&&)
 ************************************************************************/
class YYMW_API Publisher
{
public:
    ~Publisher();

    Publisher( const Publisher& )            = delete;
    Publisher& operator=( const Publisher& ) = delete;
    Publisher( Publisher&& ) noexcept;
    Publisher& operator=( Publisher&& ) noexcept;

    /// 拷贝发布
    bool publish( const void* data, std::size_t size );

    /// 拷贝发布（字符串便捷重载）
    bool publish( const std::string& data );

    /************************************************************************
     * @brief 借出一片可写缓冲区
     *
     * 达到 shm.threshold 且 provider 可用时返回共享内存块；
     * 否则返回堆缓冲区（is_shm()==false），调用方式不变。
     ************************************************************************/
    [[nodiscard]] ShmBuffer borrow( std::size_t size );

    /// 零拷贝发送；所有权转移
    bool publish( ShmBuffer&& buffer );

    void shutdown();

    [[nodiscard]] bool is_initialized() const;

    // ------------------------------------------------------------------
    // 统计（诊断用）
    // ------------------------------------------------------------------
    [[nodiscard]] std::uint64_t published_count() const;
    [[nodiscard]] std::uint64_t shm_published_count() const;
    [[nodiscard]] std::uint64_t alloc_failures() const;

private:
    friend class Middleware;

    explicit Publisher( std::unique_ptr<IPublisherBackend> backend );

    std::unique_ptr<IPublisherBackend> impl_;
};

}  // namespace yymw
