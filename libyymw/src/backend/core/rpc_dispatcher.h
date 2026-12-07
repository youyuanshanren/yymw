/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   RPC 客户端派发器（DESIGN §8/§13.7）。
 * @file    rpc_dispatcher.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// =============================================================================
// RPC 客户端派发器（DESIGN §8/§13.7）。
//
// 维护 call_id(corr_id) → {promise 或 async 回调, 目标 node, 截止时间}。
//  - 应答帧到达 → resolve()（在锁内认领弹出，保证只结算一次）；
//  - 后台监控线程周期扫描 → 超时者按 RpcStatus::Timeout 结算；
//  - 对端断开 → fail_node() 批量按 TransportError 结算；
//  - shutdown() → 余量按 TransportError 结算。
// 结算统一在锁外触发（set_value / 回调），避免与等待方/用户代码形成锁死锁。
// 仅用 std 原语 + PAL 单调时钟；命名一律 yymw。
// =============================================================================
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "yymw/rpc_result.h"

namespace yymw {
namespace core {

class RpcDispatcher
{
public:
    using ResultCb = std::function<void( const RpcResult& )>;

    RpcDispatcher() = default;

    ~RpcDispatcher() { stop(); }

    RpcDispatcher( const RpcDispatcher& )            = delete;
    RpcDispatcher& operator=( const RpcDispatcher& ) = delete;

    /// 启动超时监控线程（幂等）。
    void start( std::uint32_t scan_ms = 40 )
    {
        bool expected = false;
        if ( !started_.compare_exchange_strong( expected, true ) )
        {
            return;
        }
        scan_ms_ = scan_ms ? scan_ms : 40u;
        stop_.store( false );
        thr_ = std::thread( &RpcDispatcher::run, this );
    }

    /// 停止监控线程并把所有在途调用按 TransportError 结算。
    void stop()
    {
        if ( !started_.exchange( false ) )
        {
            return;
        }
        stop_.store( true );
        if ( thr_.joinable() )
        {
            thr_.join();
        }
        cancel_all( RpcStatus::TransportError, "backend shutdown" );
    }

    std::uint32_t new_id()
    {
        std::lock_guard<std::mutex> lk( m_ );
        std::uint32_t id = ++next_;
        if ( id == 0 )
        {
            id = ++next_;
        }
        return id;
    }

    /// 登记同步调用（返回 future 供等待）。
    std::future<RpcResult> register_sync( std::uint32_t id,
                                          const std::string& node,
                                          std::uint64_t deadline_ms )
    {
        auto pr  = std::make_shared<std::promise<RpcResult>>();
        auto fut = pr->get_future();
        std::lock_guard<std::mutex> lk( m_ );
        pending_[ id ] = Pending { pr, nullptr, node, deadline_ms };
        return fut;
    }

    /// 登记异步调用（应答/超时经 cb 触发）。
    void register_async( std::uint32_t id,
                         const std::string& node,
                         std::uint64_t deadline_ms,
                         ResultCb cb )
    {
        std::lock_guard<std::mutex> lk( m_ );
        pending_[ id ] =
            Pending { nullptr, std::move( cb ), node, deadline_ms };
    }

    /// 发送失败等场景下撤登记（不结算）。
    void drop( std::uint32_t id )
    {
        std::lock_guard<std::mutex> lk( m_ );
        pending_.erase( id );
    }

    /// 应答到达：认领并结算。返回是否命中一个在途调用。
    bool resolve( std::uint32_t id, const RpcResult& r )
    {
        Pending p;
        {
            std::lock_guard<std::mutex> lk( m_ );
            auto it = pending_.find( id );
            if ( it == pending_.end() )
            {
                return false;
            }
            p = std::move( it->second );
            pending_.erase( it );
        }
        fire( p, r );
        return true;
    }

    /// 对端断开：批量结算该 node 的全部在途调用。
    void fail_node( const std::string& node,
                    RpcStatus st,
                    const std::string& msg )
    {
        std::vector<Pending> hits;
        {
            std::lock_guard<std::mutex> lk( m_ );
            for ( auto it = pending_.begin(); it != pending_.end(); )
            {
                if ( it->second.node == node )
                {
                    hits.push_back( std::move( it->second ) );
                    it = pending_.erase( it );
                }
                else
                {
                    ++it;
                }
            }
        }
        RpcResult r { st, std::string(), msg };
        for ( auto& p : hits )
        {
            fire( p, r );
        }
    }

private:
    struct Pending
    {
        std::shared_ptr<std::promise<RpcResult>> pr;
        ResultCb cb;
        std::string node;
        std::uint64_t deadline_ms;  // 单调时钟毫秒
    };

    static void fire( Pending& p, const RpcResult& r )
    {
        if ( p.pr )
        {
            try
            {
                p.pr->set_value( r );
            }
            catch ( ... )
            {
                // 已结算（future 放弃）：忽略重复 set
            }
        }
        else if ( p.cb )
        {
            p.cb( r );
        }
    }

    void cancel_all( RpcStatus st, const std::string& msg )
    {
        std::vector<Pending> all;
        {
            std::lock_guard<std::mutex> lk( m_ );
            for ( auto& kv : pending_ )
            {
                all.push_back( std::move( kv.second ) );
            }
            pending_.clear();
        }
        RpcResult r { st, std::string(), msg };
        for ( auto& p : all )
        {
            fire( p, r );
        }
    }

    void run();

    std::mutex m_;
    std::uint32_t next_ = 0;
    std::unordered_map<std::uint32_t, Pending> pending_;

    std::atomic<bool> started_ { false };
    std::atomic<bool> stop_ { false };
    std::uint32_t scan_ms_ = 40;
    std::thread thr_;
};

}  // namespace core
}  // namespace yymw
