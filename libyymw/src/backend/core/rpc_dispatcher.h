/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   RPC 客户端派发器（DESIGN §8/§13.7）
 * @file    rpc_dispatcher.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 维护 call_id(corr_id) → {promise 或 async 回调, 目标 node, 截止时间}。
 *  - 应答帧到达 → resolve()（在锁内认领弹出，保证只结算一次）；
 *  - 后台监控线程周期扫描 → 超时者按 RpcStatus::Timeout 结算；
 *  - 对端断开 → fail_node() 批量按 TransportError 结算；
 *  - shutdown() → 余量按 TransportError 结算。
 * 结算统一在锁外触发（set_value / 回调），避免与等待方/用户代码形成锁死锁。
 * 仅用 std 原语 + PAL 单调时钟；命名一律 yymw。
 ************************************************************************/

#pragma once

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

/************************************************************************
 * @brief   RPC 客户端派发器，登记在途调用并按应答/超时/断连统一结算
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class RpcDispatcher
{
public:
    using ResultCb = std::function<void( const RpcResult& )>;

    /************************************************************************
     * @brief   构造默认的 RpcDispatcher 对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    RpcDispatcher() = default;

    /************************************************************************
     * @brief   销毁 RpcDispatcher 对象并停止监控线程
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ~RpcDispatcher() { stop(); }

    /************************************************************************
     * @brief   禁用拷贝构造与拷贝赋值
     * @param   RpcDispatcher 被禁用拷贝的源对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    RpcDispatcher( const RpcDispatcher& )            = delete;
    RpcDispatcher& operator=( const RpcDispatcher& ) = delete;

    /************************************************************************
     * @brief   启动超时监控线程，重复调用无效
     * @param   scan_ms 扫描周期（毫秒）；0 时取默认 40
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   停止监控线程并把所有在途调用按 TransportError 结算
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   分配一个新的调用 id，跳过 0 防止碰撞
     * @return  新的调用 id
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   登记同步调用
     * @param   id 调用 id
     * @param   node 目标节点 id
     * @param   deadline_ms 截止时间（单调时钟毫秒）
     * @return  关联该调用的 std::future，供等待结果
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   登记异步调用
     * @param   id 调用 id
     * @param   node 目标节点 id
     * @param   deadline_ms 截止时间（单调时钟毫秒）
     * @param   cb 结果回调；应答或超时经其触发
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void register_async( std::uint32_t id,
                         const std::string& node,
                         std::uint64_t deadline_ms,
                         ResultCb cb )
    {
        std::lock_guard<std::mutex> lk( m_ );
        pending_[ id ] =
            Pending { nullptr, std::move( cb ), node, deadline_ms };
    }

    /************************************************************************
     * @brief   撤销登记一个在途调用，不触发结算
     * @param   id 调用 id
     * **********************************************************************
     * @remarks
     * 发送失败等场景使用
     ************************************************************************/
    void drop( std::uint32_t id )
    {
        std::lock_guard<std::mutex> lk( m_ );
        pending_.erase( id );
    }

    /************************************************************************
     * @brief   应答到达：认领并结算对应在途调用
     * @param   id 调用 id
     * @param   r RPC 结果
     * @return  true 表示命中一个在途调用；false 表示无对应在途调用
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   对端断开：批量结算该节点的全部在途调用
     * @param   node 断开的节点 id
     * @param   st 结算使用的错误状态
     * @param   msg 结算使用的错误信息
     * **********************************************************************
     * @remarks
     ************************************************************************/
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
    /************************************************************************
     * @brief   在途调用记录结构
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     ************************************************************************/
    struct Pending
    {
        std::shared_ptr<std::promise<RpcResult>> pr;
        ResultCb cb;
        std::string node;
        std::uint64_t deadline_ms;  // 单调时钟毫秒
    };

    /************************************************************************
     * @brief   把结果结算给一个在途调用，promise 或回调二选一触发
     * @param   p 在途调用记录
     * @param   r RPC 结果
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   结算全部在途调用并清空登记表
     * @param   st 结算使用的错误状态
     * @param   msg 结算使用的错误信息
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   超时监控线程主循环，周期扫描并结算超时调用
     * **********************************************************************
     * @remarks
     ************************************************************************/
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
