// 主题通配符匹配单测（DESIGN §5.2）。含 `a/**/b` 命中 `a/b`（零层）。
#include <cstdio>
#include <string>

#include "topic_matcher.h"

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            return 1;                                                                       \
        }                                                                                   \
    } while (0)

using yymw::core::TopicMatcher;

int main()
{
    // 精确主题
    CHECK(TopicMatcher::matches("a/b/c", "a/b/c"));
    CHECK(!TopicMatcher::matches("a/b/c", "a/b"));
    CHECK(!TopicMatcher::matches("a/b", "a/b/c"));

    // 单层通配符 `*`：恰好一段，不跨层
    CHECK(TopicMatcher::matches("sport/*/score", "sport/football/score"));
    CHECK(!TopicMatcher::matches("sport/*/score", "sport/football/home/score"));
    CHECK(TopicMatcher::matches("a/*/c", "a/b/c"));
    CHECK(!TopicMatcher::matches("a/*/c", "a/b/b2/c"));

    // 多层通配符 `**`：零或多层，使 a/**/b 命中 a/b（零层）
    CHECK(TopicMatcher::matches("a/**/b", "a/b"));
    CHECK(TopicMatcher::matches("a/**/b", "a/x/b"));
    CHECK(TopicMatcher::matches("a/**/b", "a/x/y/b"));
    CHECK(!TopicMatcher::matches("a/**/b", "a/x/y"));

    // 前缀 `**`
    CHECK(TopicMatcher::matches("root/**", "root"));
    CHECK(TopicMatcher::matches("root/**", "root/a/b/c"));

    // 尾部 `#`（等价多层）
    CHECK(TopicMatcher::matches("cam/#", "cam"));
    CHECK(TopicMatcher::matches("cam/#", "cam/front/left"));

    // 组合
    CHECK(TopicMatcher::matches("*/**", "x"));
    CHECK(TopicMatcher::matches("*/**", "x/y/z"));

    // 有状态接口
    TopicMatcher tm("vehicle/*/telemetry");
    CHECK(tm.valid());
    CHECK(tm.match("vehicle/1/telemetry"));
    CHECK(!tm.match("vehicle/1/2/telemetry"));

    // 校验辅助
    CHECK(yymw::core::is_valid_exact_topic("a/b/c"));
    CHECK(!yymw::core::is_valid_exact_topic("a//b"));   // 连续斜杠非法
    CHECK(!yymw::core::is_valid_exact_topic(""));       // 空非法
    CHECK(!yymw::core::is_valid_exact_topic("a/b "));   // 段内空白非法
    CHECK(yymw::core::is_valid_pattern("a/**/b"));
    CHECK(yymw::core::is_valid_pattern("sport/*/score"));
    CHECK(!yymw::core::is_valid_pattern("a/x*y/z"));    // 段内混合通配不支持

    std::printf("test_topic_matcher: OK\n");
    return 0;
}
