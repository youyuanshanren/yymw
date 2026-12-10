// 定时器小顶堆单测（DESIGN §6.3 单事件循环定时源）：到期序、同刻 FIFO、
// nextTimeoutMs 等待时长、回调内再登记安全、clear/size。
#include <cstdint>
#include <functional>
#include <vector>

#include "catch.hpp"

#include "timer_heap.h"

using namespace yymw::core;

TEST_CASE( "timer heap: expire order & same-deadline FIFO" )
{
    TimerHeap t;
    std::vector<int> fired;

    // 同刻 3 个：按登记序 FIFO；错刻 1 个：按到期时刻升序
    t.add( 100, [&fired] { fired.push_back( 1 ); } );
    t.add( 100, [&fired] { fired.push_back( 2 ); } );
    t.add( 50, [&fired] { fired.push_back( 3 ); } );
    t.add( 100, [&fired] { fired.push_back( 4 ); } );
    CHECK( t.size() == 4 );

    // 到期前：无输出
    std::vector<TimerHeap::Callback> out;
    t.expire( 49, out );
    CHECK( out.empty() );
    CHECK( t.size() == 4 );

    // t=100：50 的先执行，随后同刻三个按登记序
    t.expire( 100, out );
    REQUIRE( out.size() == 4 );
    for ( auto& cb : out )
    {
        cb();
    }
    CHECK( fired == std::vector<int> { 3, 1, 2, 4 } );
    CHECK( t.size() == 0 );
    CHECK( t.nextTimeoutMs( 100, 200 ) == 200 );  // 空堆返回 cap
}

TEST_CASE( "timer heap: nextTimeoutMs semantics" )
{
    TimerHeap t;
    // 空堆：返回 cap
    CHECK( t.nextTimeoutMs( 1000, 200 ) == 200 );

    t.add( 1050, [] {} );
    // 未到期：返回剩余毫秒
    CHECK( t.nextTimeoutMs( 1000, 200 ) == 50 );
    // 剩余超过 cap：截断为 cap
    t.add( 1500, [] {} );
    CHECK( t.nextTimeoutMs( 1000, 200 ) == 50 );
    // 已到期：返回 0
    CHECK( t.nextTimeoutMs( 1050, 200 ) == 0 );
    CHECK( t.nextTimeoutMs( 2000, 200 ) == 0 );
}

TEST_CASE( "timer heap: re-arm inside callback" )
{
    // 事件循环核心用法：回调内 add 新定时器（拨号退避重排）必须安全
    TimerHeap t;
    int count = 0;

    // 回调内再登记一次自身（续 10ms），共 3 轮
    std::function<void()> chain;
    chain = [ &t, &count, &chain ]
    {
        ++count;
        if ( count < 3 )
        {
            t.add( 1000, chain );
        }
    };
    t.add( 1000, chain );

    for ( int i = 0; i < 5; ++i )
    {
        std::vector<TimerHeap::Callback> out;
        t.expire( 1000 + static_cast<std::int64_t>( i ) * 10, out );
        for ( auto& cb : out )
        {
            cb();
        }
    }
    CHECK( count == 3 );
    CHECK( t.size() == 0 );
}

TEST_CASE( "timer heap: clear" )
{
    TimerHeap t;
    t.add( 10, [] {} );
    t.add( 20, [] {} );
    CHECK( t.size() == 2 );
    t.clear();
    CHECK( t.size() == 0 );
    std::vector<TimerHeap::Callback> out;
    t.expire( 1000, out );
    CHECK( out.empty() );
}
