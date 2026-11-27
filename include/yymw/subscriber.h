#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "yymw/export.h"
#include "yymw/message.h"

namespace yymw {

class ISubscriberBackend;
class Middleware;

/************************************************************************
 * @brief 订阅者
 *
 * 支持两种回调：
 *   - MessageHandler：推荐，可判断 is_shm() 并零拷贝持有段；
 *   - LegacyHandler：兼容 libmw 旧签名，内部会拷贝一份。
 ************************************************************************/
class YYMW_API Subscriber
{
public:
    using MessageHandler =
        std::function<void( const Message& )>;

    using LegacyHandler =
        std::function<void( const std::uint8_t*, std::size_t, const std::string& )>;

    ~Subscriber();

    Subscriber( const Subscriber& )            = delete;
    Subscriber& operator=( const Subscriber& ) = delete;
    Subscriber( Subscriber&& ) noexcept;
    Subscriber& operator=( Subscriber&& ) noexcept;

    void shutdown();

    [[nodiscard]] bool is_initialized() const;

    // ------------------------------------------------------------------
    // 统计
    // ------------------------------------------------------------------
    [[nodiscard]] std::uint64_t received_count() const;
    [[nodiscard]] std::uint64_t shm_received_count() const;
    [[nodiscard]] std::uint64_t attach_failures() const;
    [[nodiscard]] std::uint64_t duplicate_dropped() const;

private:
    friend class Middleware;

    explicit Subscriber( std::unique_ptr<ISubscriberBackend> backend );

    std::unique_ptr<ISubscriberBackend> impl_;
};

}  // namespace yymw
