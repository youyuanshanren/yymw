#!/bin/bash
# =============================================================================
# build_qnx.sh — yymw QNX aarch64 编译性检查
#
# 参考 xms_service/lk2a_8775_meter/scripts/buildQnx.sh 的工具链加载方式。
# 只做交叉编译验证（shm 层 + QNX 共享内存模型），不做运行时测试：
#   - 使用 YYMW_SHM_ONLY=ON，只编译共享内存层，不依赖 zenoh；
#   - QnxPosix 与 QnxTypedMem（posix_typed_mem_open + MAP_PHYS）。
#
# 用法:
#   ./build_qnx.sh          编译检查（增量）
#   ./build_qnx.sh clean    删除 build-qnx 后全量编译
#   ./build_qnx.sh env      只加载 QNX 环境，不编译
#
# 环境变量（可选覆盖）:
#   HQX_TOOLCHAIN_PATH  QNX SDP 安装路径，
#                       默认 /mnt/hdd_data/03-Project/00-toolchain/qnx710_hqx4560_es11
# =============================================================================

_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
_PROJ_DIR="$(cd "$_SCRIPT_DIR/.." && pwd)"
: "${HQX_TOOLCHAIN_PATH:=/mnt/hdd_data/03-Project/00-toolchain/qnx710_hqx4560_es11}"
_BUILD_DIR="$_PROJ_DIR/build-qnx"

_DO_CLEAN=0
_DO_ENV_ONLY=0
case "${1:-}" in
    ""|build)  ;;
    clean)     _DO_CLEAN=1 ;;
    env)       _DO_ENV_ONLY=1 ;;
    -h|--help) sed -n '2,22p' "${BASH_SOURCE[0]:-$0}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "[build_qnx] 未知参数: $1（支持: clean | env | -h）" >&2; exit 1 ;;
esac

# ---- 1. 加载 QNX SDK 环境（与 buildQnx.sh 一致） ----
if [ ! -f "$HQX_TOOLCHAIN_PATH/qnxsdp-env.sh" ]; then
    echo "[build_qnx] ERROR: qnxsdp-env.sh 不存在: $HQX_TOOLCHAIN_PATH" >&2
    exit 1
fi
# shellcheck disable=SC1091
source "$HQX_TOOLCHAIN_PATH/qnxsdp-env.sh" || { echo "[build_qnx] 加载失败" >&2; exit 1; }

echo "[build_qnx] QNX_HOST   = $QNX_HOST"
echo "[build_qnx] QNX_TARGET = $QNX_TARGET"
command -v q++ >/dev/null 2>&1 || { echo "[build_qnx] ERROR: q++ 不在 PATH" >&2; exit 1; }

if [ "$_DO_ENV_ONLY" = "1" ]; then
    echo "[build_qnx] 仅加载环境。手动编译:"
    echo "  cmake -S $_PROJ_DIR -B $_BUILD_DIR \\"
    echo "        -DCMAKE_TOOLCHAIN_FILE=$_PROJ_DIR/cmake/qnx-aarch64.toolchain.cmake \\"
    echo "        -DYYMW_SHM_ONLY=ON && cmake --build $_BUILD_DIR -j\$(nproc)"
    exit 0
fi

# ---- 2. 配置 + 编译 ----
if [ "$_DO_CLEAN" = "1" ]; then
    echo "[build_qnx] 清理 $_BUILD_DIR ..."
    rm -rf "$_BUILD_DIR"
fi

echo "[build_qnx] cmake configure (shm-only, aarch64le) ..."
cmake -S "$_PROJ_DIR" -B "$_BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$_PROJ_DIR/cmake/qnx-aarch64.toolchain.cmake" \
    -DYYMW_SHM_ONLY=ON \
    -DYYMW_BUILD_SHARED=OFF \
    -DYYMW_BUILD_EXAMPLES=OFF \
    -DYYMW_BUILD_TESTS=OFF || { echo "[build_qnx] cmake 配置失败" >&2; exit 1; }

echo "[build_qnx] cmake build ..."
cmake --build "$_BUILD_DIR" -j"$(nproc)" || { echo "[build_qnx] 编译失败" >&2; exit 1; }

echo "[build_qnx] 编译检查通过，产物:"
ls -l "$_BUILD_DIR/output/lib/" 2>/dev/null
echo "[build_qnx] 完成（仅编译性检查，typed-mem 运行时验证需在目标机上执行）"
