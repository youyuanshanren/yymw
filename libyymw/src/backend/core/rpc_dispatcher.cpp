/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自研 core 后端：rpc_dispatcher.cpp
 * @file    rpc_dispatcher.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "rpc_dispatcher.h"

#include "../../pal/pal_time.h"

namespace yymw {
namespace core {

void RpcDispatcher::run()
{
    while ( !stop_.load() )
    {
        for ( std::uint32_t s = 0; s < scan_ms_ && !stop_.load(); s += 10 )
        {
            pal::sleep_ms( 10 );
        }
        if ( stop_.load() )
        {
            break;
        }
        const std::uint64_t now = pal::now_ms();
        std::vector<Pending> expired;
        {
            std::lock_guard<std::mutex> lk( m_ );
            for ( auto it = pending_.begin(); it != pending_.end(); )
            {
                if ( now >= it->second.deadline_ms )
                {
                    expired.push_back( std::move( it->second ) );
                    it = pending_.erase( it );
                }
                else
                {
                    ++it;
                }
            }
        }
        RpcResult r { RpcStatus::Timeout, std::string(), "rpc call timeout" };
        for ( auto& p : expired )
        {
            fire( p, r );
        }
    }
}

}  // namespace core
}  // namespace yymw
