/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   回调线程池 + 每订阅者保序串行（DESIGN §4.3/§13.1）。
 * @file    callback_executor.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 回调线程池 + 每订阅者保序串行（DESIGN §4.3/§13.1）。
// 传输线程只 post 任务，从不直接调用业务回调；同一 Lane 串行，
// 不同 Lane 并行。Lane 采用 shared_ptr 自持有，规避线程内销毁自身。
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace yymw {
namespace core {

class CallbackExecutor;

class Lane : public std::enable_shared_from_this<Lane>
{
public:
    explicit Lane( CallbackExecutor* owner )
        : owner_( owner )
    {
    }

private:
    friend class CallbackExecutor;
    std::mutex m;
    std::deque<std::function<void()>> q;
    bool busy = false;
    CallbackExecutor* owner_;
};

class CallbackExecutor
{
public:
    CallbackExecutor() = default;
    ~CallbackExecutor();

    CallbackExecutor( const CallbackExecutor& )            = delete;
    CallbackExecutor& operator=( const CallbackExecutor& ) = delete;

    void start( std::size_t threads );
    /// 停止并 join 全部 worker；已入队任务会被丢弃（业务侧 shutdown 负责
    /// flush）。
    void stop();

    [[nodiscard]] std::shared_ptr<Lane> make_lane();

    /// 在指定 lane 上串行执行 fn；lane 为空时直接在调用线程执行（不阻塞传输）。
    void post( const std::shared_ptr<Lane>& lane, std::function<void()> fn );

private:
    void run();
    void drain( const std::shared_ptr<Lane>& lane );

    std::vector<std::thread> workers_;
    std::mutex qm_;
    std::condition_variable qcv_;
    std::deque<std::function<void()>> tasks_;
    std::atomic<bool> stop_ { false };
    bool started_ = false;
};

}  // namespace core
}  // namespace yymw
