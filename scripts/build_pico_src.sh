#!/bin/bash
# =============================================================================
# build_pico_src.sh — yymw zenoh-pico 源码模式一键构建
#
# 用 git 子模块 3rdpart/zenoh-pico-src 现编 zenoh-pico（等价于
#   cmake -DYYMW_BACKEND=zenohpico -DYYMW_ZENOH_PICO_FROM_SOURCE=ON ...），
# 便于更换工具链时随源码交叉编译。zenoh-c（Rust）不参与，仍走预编译树。
# 详见 docs/05-zenoh-backend-build.md §8。
#
# 用法:
#   ./build_pico_src.sh                 本机 Linux x64（默认）
#   ./build_pico_src.sh android         Android arm64 交叉（需 NDK）
#   ./build_pico_src.sh qnx             QNX aarch64 交叉（需 SDP 环境）
#   ./build_pico_src.sh <target> clean  删除对应 build 目录后全量重编
#
# 环境变量（可选覆盖）:
#   BUILD_TYPE       CMake 构建类型，默认 Release
#   YYMW_ZENOH_LINK  static | shared，映射 ZENOH_CPP_PREFER_STATIC（默认 static）
#   BUILD_EXAMPLES   ON/OFF，默认 OFF
#   BUILD_TESTS      ON/OFF，默认 OFF
#   ANDROID_NDK      NDK 根目录，
#                    默认 ~/android/ndk/android-ndk-r27d
#   ANDROID_ABI      默认 arm64-v8a
#   ANDROID_PLATFORM 默认 android-28
#   HQX_TOOLCHAIN_PATH  QNX SDP 安装路径，
#                    默认 /mnt/hdd_data/03-Project/00-toolchain/qnx710_hqx4560_es11
# =============================================================================

_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
_PROJ_DIR="$(cd "$_SCRIPT_DIR/.." && pwd)"
_PICO_SUBMODULE="3rdpart/zenoh-pico-src"

: "${BUILD_TYPE:=Release}"
: "${YYMW_ZENOH_LINK:=static}"
: "${BUILD_EXAMPLES:=OFF}"
: "${BUILD_TESTS:=OFF}"
: "${ANDROID_NDK:=$HOME/android/ndk/android-ndk-r27d}"
: "${ANDROID_ABI:=arm64-v8a}"
: "${ANDROID_PLATFORM:=android-28}"
: "${HQX_TOOLCHAIN_PATH:=/mnt/hdd_data/03-Project/00-toolchain/qnx710_hqx4560_es11}"

# ---- 解析参数 ----
_TARGET="linux"
_DO_CLEAN=0
for _arg in "$@"; do
    case "$_arg" in
        linux|android|qnx) _TARGET="$_arg" ;;
        clean)             _DO_CLEAN=1 ;;
        -h|--help)         sed -n '2,29p' "${BASH_SOURCE[0]:-$0}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "[build_pico_src] 未知参数: $_arg（支持: linux|android|qnx | clean | -h）" >&2; exit 1 ;;
    esac
done

_BUILD_DIR="$_PROJ_DIR/build-picosrc-$_TARGET"
case "$YYMW_ZENOH_LINK" in
    static) _PREFER_STATIC=ON  ;;
    shared) _PREFER_STATIC=OFF ;;
    *) echo "[build_pico_src] YYMW_ZENOH_LINK 只能是 static|shared（当前: $YYMW_ZENOH_LINK）" >&2; exit 1 ;;
esac

# ---- 1. 确保子模块已初始化 ----
if [ ! -f "$_PROJ_DIR/$_PICO_SUBMODULE/CMakeLists.txt" ]; then
    echo "[build_pico_src] 子模块未初始化，拉取 $_PICO_SUBMODULE ..."
    git -C "$_PROJ_DIR" submodule update --init "$_PICO_SUBMODULE" \
        || { echo "[build_pico_src] ERROR: 子模块拉取失败（内网请把 .gitmodules url 换成镜像）" >&2; exit 1; }
fi

# ---- 2. 按目标平台准备工具链参数 ----
_CMAKE_EXTRA=()
case "$_TARGET" in
    linux)
        ;;
    android)
        _NDK_TC="$ANDROID_NDK/build/cmake/android.toolchain.cmake"
        [ -f "$_NDK_TC" ] || { echo "[build_pico_src] ERROR: 找不到 NDK 工具链: $_NDK_TC（设 ANDROID_NDK）" >&2; exit 1; }
        # zenoh-pico 不识别 Android，强制复用 linux profile（NDK 自带 -DANDROID）
        _CMAKE_EXTRA+=("-DCMAKE_TOOLCHAIN_FILE=$_NDK_TC"
                       "-DANDROID_ABI=$ANDROID_ABI"
                       "-DANDROID_PLATFORM=$ANDROID_PLATFORM")
        echo "[build_pico_src] NDK = $ANDROID_NDK ($ANDROID_ABI / $ANDROID_PLATFORM)"
        ;;
    qnx)
        if [ ! -f "$HQX_TOOLCHAIN_PATH/qnxsdp-env.sh" ]; then
            echo "[build_pico_src] ERROR: qnxsdp-env.sh 不存在: $HQX_TOOLCHAIN_PATH（设 HQX_TOOLCHAIN_PATH）" >&2
            exit 1
        fi
        # shellcheck disable=SC1091
        source "$HQX_TOOLCHAIN_PATH/qnxsdp-env.sh" || { echo "[build_pico_src] QNX 环境加载失败" >&2; exit 1; }
        command -v q++ >/dev/null 2>&1 || { echo "[build_pico_src] ERROR: q++ 不在 PATH" >&2; exit 1; }
        # 子模块在 QNX 目标下会被 CMake 自动套上 3rdpart/zenoh-pico-src-patches 的 QNX 补丁
        _CMAKE_EXTRA+=("-DCMAKE_TOOLCHAIN_FILE=$_PROJ_DIR/cmake/qnx-aarch64.toolchain.cmake")
        echo "[build_pico_src] QNX_HOST   = $QNX_HOST"
        echo "[build_pico_src] QNX_TARGET = $QNX_TARGET"
        ;;
esac

# ---- 3. 配置 + 编译 ----
if [ "$_DO_CLEAN" = "1" ]; then
    echo "[build_pico_src] 清理 $_BUILD_DIR ..."
    rm -rf "$_BUILD_DIR"
fi

echo "[build_pico_src] target=$_TARGET  build-type=$BUILD_TYPE  link=$YYMW_ZENOH_LINK"
cmake -S "$_PROJ_DIR" -B "$_BUILD_DIR" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DYYMW_BACKEND=zenohpico \
    -DYYMW_ZENOH_PICO_FROM_SOURCE=ON \
    -DZENOH_CPP_PREFER_STATIC="$_PREFER_STATIC" \
    -DYYMW_BUILD_EXAMPLES="$BUILD_EXAMPLES" \
    -DYYMW_BUILD_TESTS="$BUILD_TESTS" \
    "${_CMAKE_EXTRA[@]}" || { echo "[build_pico_src] cmake 配置失败" >&2; exit 1; }

cmake --build "$_BUILD_DIR" -j"$(nproc)" || { echo "[build_pico_src] 编译失败" >&2; exit 1; }

echo "[build_pico_src] 完成，产物:"
ls -l "$_BUILD_DIR/output/lib/" 2>/dev/null
