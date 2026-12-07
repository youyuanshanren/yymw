/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   主题通配符匹配（DESIGN §5.2）。`*` 恰好一层（不匹配空段）；
 * @file    topic_matcher.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 主题通配符匹配（DESIGN §5.2）。`*` 恰好一层（不匹配空段）；
// `**`/`#` 匹配任意多层（含零层），使 `a/**/b` 命中 `a/b`。
#include <string>
#include <vector>

namespace yymw {
namespace core {

class TopicMatcher
{
public:
    TopicMatcher() = default;
    explicit TopicMatcher( const std::string& pattern );

    /// 编译订阅表达式为段序列（含 `**`/`#` 标记）。
    void compile( const std::string& pattern );

    /// 判断精确主题是否匹配本表达式。
    [[nodiscard]] bool match( const std::string& topic ) const;

    [[nodiscard]] const std::string& pattern() const { return pattern_; }

    [[nodiscard]] bool valid() const { return !pattern_.empty(); }

    /// 无状态便捷接口。
    static bool matches( const std::string& pattern, const std::string& topic );

private:
    static std::vector<std::string> split( const std::string& s );

    std::string pattern_;
    std::vector<std::string> segs_;
    bool has_multiseg_ = false;  // 是否含 `**`/`#`
};

/// 主题规范化校验（DESIGN §5.1）：非空、无连续 `/`、段内无空白。
/// 仅用于"精确发布主题"校验；订阅表达式允许含通配符段。
/************************************************************************
 * @brief   是否 valid exact topic
 * @param   topic
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool is_valid_exact_topic( const std::string& topic );
/************************************************************************
 * @brief   是否 valid pattern
 * @param   pattern
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool is_valid_pattern( const std::string& pattern );

}  // namespace core
}  // namespace yymw
