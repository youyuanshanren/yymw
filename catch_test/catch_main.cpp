// Catch2 实现体的唯一展开点。
//
// Catch2 v2 单头文件在未定义 CATCH_CONFIG_MAIN / CATCH_CONFIG_RUNNER /
// CATCH_CONFIG_EXTERNAL_INTERFACES 时只提供声明（内部宏 CATCH_IMPL 不定义，
// catch.hpp 第 8804 行起的实现块整体不参与编译）。
// 因此把 CATCH_CONFIG_MAIN 集中到本文件并编成静态库 CatchMain，即可让 20 多个
// 测试可执行文件各自只解析声明部分，实现体只编译一次。
//
// 注意：不要在其它测试源文件中重新定义 CATCH_CONFIG_MAIN，否则：
//   1) 实现体退回每个 TU 各编一遍（单测构建时间约翻倍）；
//   2) 该 TU 的宏集合与 CatchPch 预编译头不一致，GCC 会拒用 PCH 并静默回退全量编译。
#define CATCH_CONFIG_MAIN
#include "catch.hpp"
