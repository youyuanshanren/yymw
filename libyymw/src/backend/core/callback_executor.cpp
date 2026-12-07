/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   无 lane：直接在池上执行（不保证顺序）
 * @file    callback_executor.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "callback_executor.h"

#include <utility>

namespace yymw {
namespace core {

CallbackExecutor::~CallbackExecutor()
{
    stop();
}

void CallbackExecutor::start( std::size_t threads )
{
    std::lock_guard<std::mutex> lk( qm_ );
    if ( started_ )
    {
        return;
    }
    started_ = true;
    stop_.store( false );
    if ( threads == 0 )
    {
        threads = 1;
    }
    for ( std::size_t i = 0; i < threads; ++i )
    {
        workers_.emplace_back( &CallbackExecutor::run, this );
    }
}

void CallbackExecutor::stop()
{
    {
        std::lock_guard<std::mutex> lk( qm_ );
        if ( !started_ )
        {
            return;
        }
        started_ = false;
        stop_.store( true );
        qcv_.notify_all();
    }
    for ( auto& t : workers_ )
    {
        if ( t.joinable() )
        {
            t.join();
        }
    }
    workers_.clear();
}

std::shared_ptr<Lane> CallbackExecutor::make_lane()
{
    return std::make_shared<Lane>( this );
}

void CallbackExecutor::run()
{
    for ( ;; )
    {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lk( qm_ );
            qcv_.wait( lk,
                       [ this ] { return stop_.load() || !tasks_.empty(); } );
            if ( stop_.load() && tasks_.empty() )
            {
                return;
            }
            task = std::move( tasks_.front() );
            tasks_.pop_front();
        }
        task();
    }
}

void CallbackExecutor::post( const std::shared_ptr<Lane>& lane,
                             std::function<void()> fn )
{
    if ( !lane )
    {
        // 无 lane：直接在池上执行（不保证顺序）
        {
            std::lock_guard<std::mutex> lk( qm_ );
            if ( stop_.load() )
            {
                return;
            }
            tasks_.push_back( std::move( fn ) );
            qcv_.notify_one();
        }
        return;
    }
    std::lock_guard<std::mutex> lk( lane->m );
    if ( stop_.load() )
    {
        return;
    }
    lane->q.push_back( std::move( fn ) );
    if ( lane->busy )
    {
        return;  // 已有 drain 在处理，保序即可
    }
    lane->busy = true;
    {
        std::lock_guard<std::mutex> plk( qm_ );
        if ( stop_.load() )
        {
            lane->busy = false;
            return;
        }
        // drain 持 lane 的 shared_from_this，确保 lane 存活
        tasks_.push_back( [ this, l = lane ] { drain( l ); } );
        qcv_.notify_one();
    }
}

void CallbackExecutor::drain( const std::shared_ptr<Lane>& lane )
{
    for ( ;; )
    {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk( lane->m );
            if ( lane->q.empty() )
            {
                lane->busy = false;
                return;
            }
            fn = std::move( lane->q.front() );
            lane->q.pop_front();
        }
        fn();  // 业务回调在 worker 线程执行，异常不外溢
    }
}

}  // namespace core
}  // namespace yymw
