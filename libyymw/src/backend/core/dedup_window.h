/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   接收端去重窗口（DESIGN §5.4）。按 (source_node, seq)
 * 在环形位图窗口内去重。
 * @file    dedup_window.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 接收端去重窗口（DESIGN §5.4）。按 (source_node, seq) 在环形位图窗口内去重。
// 语义为"连接内可靠 + 去重"，TCP 有序到达时基本不触发丢弃。
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace yymw {
namespace core {

class DedupWindow
{
public:
    explicit DedupWindow( std::size_t window = 1024 )
        : window_( window ? window : 1024 )
    {
    }

    /// 首次见到返回 false（非重复）；重复返回 true。
    /// 滑动窗口语义：base = 窗口内最低保留序号，覆盖 [base, base+window)。
    /// 窗口内任意已见过的序号（含回退的旧序号）都判重复；越过窗口上限才前移
    /// base。
    bool seen( const std::string& src, std::uint64_t seq )
    {
        std::lock_guard<std::mutex> lk( m_ );
        Entry& e = map_[ src ];
        if ( !e.init )
        {
            e.init = true;
            e.base = seq;
            e.bits.assign( window_, false );
            e.bits[ seq % window_ ] = true;
            return false;
        }
        if ( seq >= e.base )
        {
            if ( seq - e.base >= window_ )
            {
                // 超出窗口容量：前移 base 使 seq 落在末尾，清空旧位图
                e.base = seq - window_ + 1;
                std::fill( e.bits.begin(), e.bits.end(), false );
            }
        }
        else
        {
            // seq < base：过旧（已滑出窗口）保守判为重复丢弃
            if ( e.base - seq >= window_ )
            {
                return true;
            }
        }
        bool dup                = e.bits[ seq % window_ ];
        e.bits[ seq % window_ ] = true;
        return dup;
    }

    void forget( const std::string& src )
    {
        std::lock_guard<std::mutex> lk( m_ );
        map_.erase( src );
    }

private:
    struct Entry
    {
        bool init          = false;
        std::uint64_t base = 0;
        std::vector<bool> bits;
    };

    std::size_t window_;
    std::mutex m_;
    std::unordered_map<std::string, Entry> map_;
};

}  // namespace core
}  // namespace yymw
