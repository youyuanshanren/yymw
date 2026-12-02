#!/bin/bash
# =============================================================================
# package.sh — yymw 预编译产物打包脚本
#
# 自动产出目标结构（与 xms_service 3rd/yymw 集成包一致的目录布局）：
#   <dist>/yymw/
#   ├── CMakeLists.txt            集成包入口（include cmake/yymw/yymwConfig.cmake）
#   ├── README.md                 集成包说明
#   ├── MANIFEST.txt              来源 commit + sha256 清单（自动生成）
#   ├── include/{yymw,yyshm}/     头文件
#   ├── lib/<platform>/           libyymw.a（zenoh 已合并）+ libyymw.so
#   └── cmake/yymw/               find_package(yymw) 配置
#
# 用法:
#   scripts/package.sh                      # 只打包 linux-x64（默认）
#   scripts/package.sh --platform linux-x64 --platform android-arm64 \
#                      --platform qnx-aarch64
#   scripts/package.sh --clean [dist_dir]   # 清空目标目录后重新打包
#   scripts/package.sh /path/to/dist ...    # 自定义输出目录
#
# 选项:
#   --platform P    重复指定: linux-x64 | android-arm64 | qnx-aarch64
#   --clean         打包前清空输出目录
#   -h|--help       帮助
#
# 环境变量（可选）:
#   ANDROID_NDK         Android NDK 路径（android 平台必须）
#   ANDROID_PLATFORM    android-api（默认 android-28）
#   HQX_TOOLCHAIN_PATH  QNX SDP 路径（默认与 build_qnx.sh 一致）
# =============================================================================
set -euo pipefail

_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
_PROJ_DIR="$(cd "$_SCRIPT_DIR/.." && pwd)"
_DIST_DIR="$_PROJ_DIR/dist/yymw"
: "${HQX_TOOLCHAIN_PATH:=/mnt/hdd_data/03-Project/00-toolchain/qnx710_hqx4560_es11}"
: "${ANDROID_PLATFORM:=android-28}"
: "${ANDROID_NDK:=/home/wangyongliang/android/ndk/android-ndk-r27d}"
_PLATFORMS=()
_DO_CLEAN=0
while [ $# -gt 0 ]; do
    case "$1" in
        --platform) _PLATFORMS+=("$2"); shift 2 ;;
        --clean)    _DO_CLEAN=1; shift ;;
        -h|--help)  sed -n '2,33p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *)          _DIST_DIR="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"; shift ;;
    esac
done
[ ${#_PLATFORMS[@]} -eq 0 ] && _PLATFORMS=(linux-x64)

for _p in "${_PLATFORMS[@]}"; do
    case "$_p" in
        linux-x64|android-arm64|qnx-aarch64) ;;
        *) echo "[pkg] ERROR: 未知平台: $_p" >&2; exit 1 ;;
    esac
done

echo "[pkg] 项目   : $_PROJ_DIR"
echo "[pkg] 输出   : $_DIST_DIR"
echo "[pkg] 平台   : ${_PLATFORMS[*]}"

[ "$_DO_CLEAN" = "1" ] && { echo "[pkg] 清理 $_DIST_DIR ..."; rm -rf "$_DIST_DIR"; }
mkdir -p "$_DIST_DIR"

_SRC_COMMIT="$(git -C "$_PROJ_DIR" rev-parse HEAD 2>/dev/null || echo unknown)"
_SRC_DESC="$(git -C "$_PROJ_DIR" log -1 --pretty=%s 2>/dev/null || echo unknown)"
_VERSION="$(grep -m1 -A5 '^project(' "$_PROJ_DIR/CMakeLists.txt" | sed -n 's/.*VERSION[[:space:]]*\([0-9.]*\).*/\1/p' | head -1)"

# -----------------------------------------------------------------------------
# ar -M 合并静态库：把 zenoh 归档并入 libyymw.a，产出自包含归档
# 用法: _merge_static <ar> <out.a> <yymw.a> <zenoh.a>
# -----------------------------------------------------------------------------
_merge_static() {
    local _ar="$1" _out="$2" _yymw="$3" _zenoh="$4"
    rm -f "$_out"
    (cd "$(dirname "$_out")" && "$_ar" -M <<MERGE
create $(basename "$_out")
addlib $(realpath "$_yymw")
addlib $(realpath "$_zenoh")
save
end
MERGE
    )
}

# -----------------------------------------------------------------------------
# 通用构建: _build <platform> <build_dir> <shared ON/OFF> <extra cmake args...>
# -----------------------------------------------------------------------------
_build() {
    local _platform="$1" _bdir="$2" _shared="$3"; shift 3
    echo "[pkg] configure $_platform ($_shared) -> $_bdir"
    cmake -S "$_PROJ_DIR" -B "$_bdir" \
        -DCMAKE_BUILD_TYPE=Release \
        -DYYMW_BUILD_SHARED="$_shared" \
        -DYYMW_BUILD_EXAMPLES=OFF \
        -DYYMW_BUILD_TESTS=OFF \
        "$@" || { echo "[pkg] ERROR: cmake 配置失败" >&2; exit 1; }
    cmake --build "$_bdir" -j"$(nproc)" || { echo "[pkg] ERROR: 编译失败" >&2; exit 1; }
}

# 收集单平台产物到 dist
_collect() {
    local _platform="$1" _bdir="$2" _zenoh="$3" _ar="$4"
    local _libdir="$_DIST_DIR/lib/$_platform"
    mkdir -p "$_libdir"

    # 共享库（动态版 zenoh 依赖随包处理，见 qnx 分支）
    if [ -f "$_bdir/output/lib/libyymw.so" ]; then
        cp "$_bdir/output/lib/libyymw.so" "$_libdir/"
    fi

    # 静态库 + zenoh 合并
    if [ -f "$_bdir/output/lib/libyymw.a" ]; then
        if [ -f "$_zenoh" ]; then
            echo "[pkg] merge static: $(basename "$_zenoh") -> libyymw.a"
            _merge_static "$_ar" "$_libdir/libyymw.a" "$_bdir/output/lib/libyymw.a" "$_zenoh"
        else
            cp "$_bdir/output/lib/libyymw.a" "$_libdir/"
        fi
    fi
    ls -l "$_libdir"
}

# ------------------------------- linux-x64 ----------------------------------
_pkg_linux() {
    local _broot="$_PROJ_DIR/build-pkg/linux-x64"
    local _zenoh_a="$_PROJ_DIR/3rdpart/zenoh-cpp/zenoh-c/linux-x64/lib/libzenohc.a"
    [ -f "$_zenoh_a" ] || { echo "[pkg] ERROR: 缺 $_zenoh_a" >&2; exit 1; }
    _build linux-x64 "$_broot/shared" ON
    _build linux-x64 "$_broot/static" OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    _collect linux-x64 "$_broot/shared"  "" ar
    _collect linux-x64 "$_broot/static"  "$_zenoh_a" ar
}

# ------------------------------ android-arm64 -------------------------------
_pkg_android() {
    [ -n "${ANDROID_NDK:-}" ] || { echo "[pkg] ERROR: android 平台需设置 ANDROID_NDK" >&2; exit 1; }
    local _broot="$_PROJ_DIR/build-pkg/android-arm64"
    local _tc="$ANDROID_NDK/build/cmake/android.toolchain.cmake"
    local _ar="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar"
    local _zenoh_a="$_PROJ_DIR/3rdpart/zenoh-cpp/zenoh-pico/android-arm64/lib/libzenohpico.a"
    [ -f "$_tc" ] || { echo "[pkg] ERROR: 缺 $_tc" >&2; exit 1; }
    [ -f "$_zenoh_a" ] || { echo "[pkg] ERROR: 缺 $_zenoh_a" >&2; exit 1; }
    _build android-arm64 "$_broot/shared" ON \
        -DCMAKE_TOOLCHAIN_FILE="$_tc" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="${ANDROID_PLATFORM}"
    _build android-arm64 "$_broot/static" OFF \
        -DCMAKE_TOOLCHAIN_FILE="$_tc" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="${ANDROID_PLATFORM}" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    _collect android-arm64 "$_broot/shared" "" "$_ar"
    _collect android-arm64 "$_broot/static" "$_zenoh_a" "$_ar"
}

# ------------------------------- qnx-aarch64 --------------------------------
_pkg_qnx() {
    [ -f "$HQX_TOOLCHAIN_PATH/qnxsdp-env.sh" ] || {
        echo "[pkg] ERROR: qnxsdp-env.sh 不存在: $HQX_TOOLCHAIN_PATH" >&2; exit 1; }
    # shellcheck disable=SC1091
    source "$HQX_TOOLCHAIN_PATH/qnxsdp-env.sh"
    local _broot="$_PROJ_DIR/build-pkg/qnx-aarch64"
    local _tc="$_PROJ_DIR/cmake/qnx-aarch64.toolchain.cmake"
    local _ar="$(command -v ntoaarch64-ar || command -v ar)"
    local _zenoh_a="$_PROJ_DIR/3rdpart/zenoh-cpp/zenoh-pico/qnx-aarch64/lib/libzenohpico.a"
    local _zenoh_so="$_PROJ_DIR/3rdpart/zenoh-cpp/zenoh-pico/qnx-aarch64/lib/libzenohpico.so"
    [ -f "$_zenoh_a" ] || { echo "[pkg] ERROR: 缺 $_zenoh_a" >&2; exit 1; }
    # 静态: zenohpico .a 合并进 libyymw.a
    _build qnx-aarch64 "$_broot/static" OFF \
        -DCMAKE_TOOLCHAIN_FILE="$_tc"
    _collect qnx-aarch64 "$_broot/static" "$_zenoh_a" "$_ar"
    # 共享: QNX 预编译 .a 非 PIC，共享版动态链 zenoh-pico，运行库随包
    if [ -f "$_zenoh_so" ]; then
        _build qnx-aarch64 "$_broot/shared" ON \
            -DCMAKE_TOOLCHAIN_FILE="$_tc" -DZENOH_CPP_PREFER_STATIC=OFF
        _collect qnx-aarch64 "$_broot/shared" "" "$_ar"
        cp "$_zenoh_so" "$_DIST_DIR/lib/qnx-aarch64/"
    fi
}

# ------------------------------ 主流程 ---------------------------------------
for _p in "${_PLATFORMS[@]}"; do
    case "$_p" in
        linux-x64)    _pkg_linux ;;
        android-arm64) _pkg_android ;;
        qnx-aarch64)  _pkg_qnx ;;
    esac
done

# ---- 头文件（刷新拷贝，与最新代码一致）----
echo "[pkg] 同步头文件 ..."
rm -rf "$_DIST_DIR/include"
mkdir -p "$_DIST_DIR/include"
cp -a "$_PROJ_DIR/include/yymw" "$_PROJ_DIR/include/yyshm" "$_DIST_DIR/include/"

# ---- 集成包配置（CMakeLists / README / find_package 配置）----
echo "[pkg] 同步集成包配置 ..."
cp "$_SCRIPT_DIR/pkg/CMakeLists.txt" "$_DIST_DIR/"
cp "$_SCRIPT_DIR/pkg/README.md" "$_DIST_DIR/"
# USAGE.md 使用指南（给集成方和 examples 使用者）
cp -f "$_PROJ_DIR/docs/USAGE.md" "$_DIST_DIR/USAGE.md" 2>/dev/null \
    || cp -f "$_SCRIPT_DIR/pkg/USAGE.md" "$_DIST_DIR/USAGE.md" 2>/dev/null \
    || echo "[pkg] WARN: 没找到 USAGE.md"
mkdir -p "$_DIST_DIR/cmake/yymw"
sed "s/set(YYMW_VERSION \"[0-9.]*\")/set(YYMW_VERSION \"$_VERSION\")/" \
    "$_SCRIPT_DIR/pkg/yymwConfig.cmake" > "$_DIST_DIR/cmake/yymw/yymwConfig.cmake"
cp "$_SCRIPT_DIR/pkg/android_getrandom_shim.c" "$_DIST_DIR/cmake/yymw/"

# ---- MANIFEST.txt（来源 commit + sha256）----
echo "[pkg] 生成 MANIFEST.txt ..."
{
    echo "# yymw 预编译产物清单（本文件用于校验产物来源，更新库时必须同步刷新）"
    echo "source_repo   : $_PROJ_DIR"
    echo "source_commit : $_SRC_COMMIT"
    echo "commit_desc   : $_SRC_DESC"
    echo "build_date    : $(date +%F)"
    echo "package_ver   : $_VERSION"
    echo
    echo "# 构建配置（各平台均为 Release，静态库已将 zenoh 归档合并为自包含）："
    echo "#   linux-x64      build-pkg/linux-x64/{shared,static}   后端 zenohc（libzenohc.a 合并）"
    echo "#   android-arm64  build-pkg/android-arm64/{shared,static} NDK arm64-v8a ${ANDROID_PLATFORM}，后端 zenohpico（.a 合并）"
    echo "#   qnx-aarch64    build-pkg/qnx-aarch64/{static,shared}  qcc gcc_ntoaarch64le_gpp；"
    echo "#                  静态版合并 zenohpico .a；共享版动态链 zenoh-pico，libzenohpico.so 随包"
    echo
    echo "# 产物校验（sha256）："
    (cd "$_DIST_DIR" && find lib -type f | sort | xargs sha256sum)
} > "$_DIST_DIR/MANIFEST.txt"

echo "[pkg] 完成。产物结构:"
find "$_DIST_DIR" -maxdepth 2 -type d | sort
