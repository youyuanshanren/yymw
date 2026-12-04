# =============================================================================
# 3rd/yymw — yymw 中间件预编译包（头文件 + 三平台静态/动态库 + CMake 配置）
#
# 本目录只是“预编译产物 + 查找配置”，不参与源码编译：
#   - find_package(yymw REQUIRED)  → 见 cmake/yymw/yymwConfig.cmake
#   - add_subdirectory(3rd/yymw)   → 等价入口（直接 include 查找配置）
#
# 更新产物：在 yymw 源仓库（backend-selfbuilt 分支）执行 scripts/package.sh，
# 生成 dist/yymw 后由 temp_scripts/sync_yymw.sh 增量同步到本目录。
# =============================================================================
include("${CMAKE_CURRENT_LIST_DIR}/cmake/yymw/yymwConfig.cmake")
