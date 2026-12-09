// 预编译头（PCH）载体：自身不含 Catch2 实现体。
//
// 目的仅为让 CatchPch 目标生成一份 catch.hpp 的 .gch（约 90MB），
// 各测试可执行目标通过 target_precompile_headers(<target> REUSE_FROM CatchPch)
// 复用同一份，避免每个目标各生成一份而白占磁盘。
//
// 本文件必须与测试源文件保持完全一致的 CATCH_CONFIG_* 宏集合（此处一个都不定义），
// 否则 GCC 判定宏不匹配，PCH 失效并回退到全量解析。
#include "catch.hpp"
