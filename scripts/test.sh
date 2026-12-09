#!/bin/bash
# =============================================================================
# test.sh — yymw 单元测试构建/运行入口
#
# 目的：日常只关心某个模块时，不必把 26 个测试目标全部重编。指定测试名后
#       只构建（并运行）该目标，其余目标不受影响。
#
# 用法:
#   scripts/test.sh                     # 全量构建 + 全量 ctest
#   scripts/test.sh acl                 # 名称模糊匹配 test_acl，只构建并运行它
#   scripts/test.sh acl qos             # 多个模块
#   scripts/test.sh test_rpc_e2e        # 全名亦可
#   scripts/test.sh --list              # 列出所有测试目标
#   scripts/test.sh --build-only acl    # 只构建不运行
#   scripts/test.sh --run-only acl      # 只运行（假设已构建）
#
# 选项:
#   -j N            并行度（默认 nproc）
#   -B <dir>        构建目录（默认自动探测 build-pc / build）
#   --list          列出 ${YYMW_TEST_LIST} 中的全部目标
#   --build-only    只构建，不运行
#   --run-only      只运行，不构建
#   -h|--help       帮助
#
# 示例输出:
#   scripts/test.sh acl
#     [test] 目标     : test_acl
#     [test] 构建目录 : /path/yymw/build-pc
#     ... 构建输出 ...
#     [test] 运行 test_acl
#     ... Catch2 输出 ...
# =============================================================================
set -euo pipefail

_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
_PROJ_DIR="$(cd "$_SCRIPT_DIR/.." && pwd)"
_TEST_DIR="$_PROJ_DIR/catch_test"
_BUILD_DIR=""
_JOBS="$(nproc 2>/dev/null || echo 4)"
_DO_LIST=0
_DO_BUILD=1
_DO_RUN=1
_NAMES=()

while [ $# -gt 0 ]; do
    case "$1" in
        -j)          _JOBS="$2"; shift 2 ;;
        -j*)         _JOBS="${1#-j}"; shift ;;
        -B)          _BUILD_DIR="$2"; shift 2 ;;
        --list)      _DO_LIST=1; shift ;;
        --build-only) _DO_BUILD=1; _DO_RUN=0; shift ;;
        --run-only)  _DO_BUILD=0; _DO_RUN=1; shift ;;
        -h|--help)   sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*)          echo "[test] ERROR: 未知选项 $1" >&2; exit 1 ;;
        *)           _NAMES+=("$1"); shift ;;
    esac
done

# ---- 解析 CMakeLists.txt 中的测试清单（唯一事实来源，避免脚本与 CMake 双份维护）----
_ALL_TESTS=$(sed -n '/set(YYMW_TEST_LIST/,/)/p' "$_TEST_DIR/CMakeLists.txt" \
             | grep -oE 'test_[a-z0-9_]+' | sort)

if [ "$_DO_LIST" -eq 1 ]; then
    echo "可用测试目标（共 $(echo "$_ALL_TESTS" | wc -l) 个）:"
    echo "$_ALL_TESTS" | sed 's/^/  /'
    exit 0
fi

# ---- 构建目录探测：显式 -B 优先，否则 build-pc，再否则 build ----
if [ -z "$_BUILD_DIR" ]; then
    if [ -f "$_PROJ_DIR/build-pc/CMakeCache.txt" ]; then
        _BUILD_DIR="$_PROJ_DIR/build-pc"
    elif [ -f "$_PROJ_DIR/build/CMakeCache.txt" ]; then
        _BUILD_DIR="$_PROJ_DIR/build"
    else
        echo "[test] ERROR: 未找到已配置的构建目录，请先执行:" >&2
        echo "  cmake -S . -B build-pc -DCMAKE_BUILD_TYPE=Release -DYYMW_BUILD_TESTS=ON" >&2
        exit 1
    fi
fi
# 用作 ctest --test-dir 时必须绝对路径
_BUILD_DIR="$(cd "$_BUILD_DIR" && pwd)"

# ---- 名称解析：精确匹配优先，否则按子串模糊匹配 ----
_RESOLVED=()
for _n in "${_NAMES[@]+"${_NAMES[@]}"}"; do
    if echo "$_ALL_TESTS" | grep -qx "$_n"; then
        _RESOLVED+=("$_n")
    else
        # 前缀模糊匹配：支持 "acl" -> "test_acl"、"pubsub" -> test_pubsub_* 多条
        if [[ "$_n" == test_* ]]; then _pat="^${_n}"; else _pat="^test_${_n}"; fi
        _hit=$(echo "$_ALL_TESTS" | grep -E "$_pat" || true)
        if [ -z "$_hit" ]; then
            echo "[test] ERROR: 没有匹配 '$_n' 的测试目标，可用 --list 查看" >&2
            exit 1
        fi
        while read -r _h; do _RESOLVED+=("$_h"); done <<< "$_hit"
    fi
done

# 去重
_TARGETS=()
if [ ${#_RESOLVED[@]} -gt 0 ]; then
    while read -r _t; do _TARGETS+=("$_t"); done <<< "$(printf '%s\n' "${_RESOLVED[@]}" | sort -u)"
    echo "[test] 目标     : ${_TARGETS[*]}"
else
    echo "[test] 目标     : 全部（$(echo "$_ALL_TESTS" | wc -l) 个）"
fi
echo "[test] 构建目录 : $_BUILD_DIR"
echo "[test] 并行度   : $_JOBS"

_BUILD_ARGS=(-j "$_JOBS")
if [ ${#_TARGETS[@]} -gt 0 ]; then
    _BUILD_ARGS+=(--target "${_TARGETS[@]}")
fi

# ---- 构建 ----
if [ "$_DO_BUILD" -eq 1 ]; then
    # 重新同步构建系统：新增/删除测试文件后 target 列表会变，
    # 直接拿旧 Makefile 执行 --target 会报 "No rule to make target"。
    # 该调用读取既有 CMakeCache，不会丢失原有的 -D 参数与 toolchain 设置。
    cmake -S "$_PROJ_DIR" -B "$_BUILD_DIR" >/dev/null 2>&1 || true
    echo "[test] 构建中 ..."
    _t0=$SECONDS
    cmake --build "$_BUILD_DIR" "${_BUILD_ARGS[@]}"
    echo "[test] 构建耗时 $((SECONDS - _t0)) s"
fi

# ---- 运行 ----
if [ "$_DO_RUN" -eq 1 ]; then
    _BIN_DIR="$_BUILD_DIR/output/bin"
    if [ ${#_TARGETS[@]} -gt 0 ]; then
        for _t in "${_TARGETS[@]}"; do
            echo "[test] 运行 $_t"
            "$_BIN_DIR/$_t" -s -r compact || { echo "[test] FAILED: $_t (exit=$?)" >&2; exit 1; }
        done
    else
        # 全量走 ctest，保留 TIMEOUT / SKIP_RETURN_CODE 语义
        ctest --test-dir "$_BUILD_DIR" --output-on-failure
    fi
    echo "[test] 全部通过"
fi
