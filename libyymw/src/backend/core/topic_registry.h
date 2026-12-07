/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   主题登记表（DESIGN §5.2）：本机订阅表 + 远端订阅表（按发布者视角）。
 * @file    topic_registry.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 主题登记表（DESIGN §5.2）：本机订阅表 + 远端订阅表（按发布者视角）。
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "callback_executor.h"
#include "frame_codec.h"
#include "topic_matcher.h"

#include "yymw/message.h"

namespace yymw {
namespace core {

struct LocalSub
{
    std::uint64_t id = 0;
    TopicMatcher matcher;
    SubInfo qos;
    std::string pattern;
    std::function<void( const Message& )> handler;
    std::shared_ptr<Lane> lane;
};

class TopicRegistry
{
public:
    std::uint64_t add_local( const std::string& pattern,
                             const SubInfo& qos,
                             std::function<void( const Message& )> handler,
                             std::shared_ptr<Lane> lane );
    void remove_local( std::uint64_t id );

    /// 匹配某精确主题的全部本机订阅（返回 shared_ptr 副本，迭代期保活）。
    std::vector<std::shared_ptr<LocalSub>> match_local(
        const std::string& topic );
    std::vector<std::shared_ptr<LocalSub>> all_local();

    // ---- 本机发布表（零配置同机建连用，DESIGN_OPT §3.5）----
    /// 登记/注销本机发布的精确 topic（引用计数：同 topic 多 publisher
    /// 时取最后注销）。
    void add_local_pub( const std::string& topic );
    void remove_local_pub( const std::string& topic );
    /// 本机全部发布 topic（去重）。
    std::vector<std::string> all_local_pubs();

    // ---- 远端订阅表（node_id → 声明的 pattern 集合）----
    void add_remote( const std::string& node_id, const SubInfo& info );
    void remove_remote( const std::string& node_id,
                        const std::string& pattern );
    void clear_remote( const std::string& node_id );
    /// 哪些远端节点订阅了该精确主题。
    std::vector<std::string> peers_matching( const std::string& topic );

    void clear_all();

private:
    struct RemoteEntry
    {
        TopicMatcher matcher;
        SubInfo info;
    };

    std::mutex m_;
    std::uint64_t next_id_ = 1;
    std::vector<std::shared_ptr<LocalSub>> locals_;
    std::unordered_map<std::string, std::uint32_t>
        local_pubs_;  // topic → publisher 引用计数
    std::unordered_map<std::string, std::vector<RemoteEntry>> remotes_;
};

}  // namespace core
}  // namespace yymw
