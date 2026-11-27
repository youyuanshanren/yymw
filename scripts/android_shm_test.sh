#!/usr/bin/env bash
# ======================================================================
# Android External SHM 双进程验证脚本
#
# 前置：
#   1. 已完成 build-android（NDK + zenoh-pico Android 预编译库）
#   2. adb 设备已连接
#
# 用法：
#   ./scripts/android_shm_test.sh
#   PORT=17476 SHM_MODE=disabled ./scripts/android_shm_test.sh
# ======================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"

NDK="${ANDROID_NDK_HOME:-/home/wangyongliang/android/ndk/android-ndk-r27d}"
PICO_ROOT="${YYMW_ZENOH_PICO_ROOT:-$(cd "$ROOT/../middleware/build/android_src/out_arm64_multicast/install" && pwd)}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-android}"
DEVICE_DIR="${DEVICE_DIR:-/data/local/tmp/yymw_android}"
PORT="${PORT:-17475}"
DURATION="${DURATION:-12}"
SHM_MODE="${SHM_MODE:-external}"
PAYLOAD_SIZE="${PAYLOAD_SIZE:-1048576}"

[[ -x "$BUILD_DIR/output/bin/yymw_pub" ]] || {
    echo "missing $BUILD_DIR/output/bin/yymw_pub; build build-android first"
    exit 1
}

adb shell mkdir -p "$DEVICE_DIR"
adb push \
    "$BUILD_DIR/output/bin/yymw_pub" \
    "$BUILD_DIR/output/bin/yymw_sub" \
    "$BUILD_DIR/output/lib/libyymw.so" \
    "$PICO_ROOT/lib/libzenohpico.so" \
    "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" \
    "$DEVICE_DIR/" >/dev/null

adb shell chmod 755 "$DEVICE_DIR/yymw_pub" "$DEVICE_DIR/yymw_sub"

adb shell "cd $DEVICE_DIR && LD_LIBRARY_PATH=. ./yymw_sub \
           --listen tcp/127.0.0.1:$PORT --duration $DURATION --shm $SHM_MODE \
           > sub.log 2>&1" &
SUB_PID=$!

sleep 2

adb shell "cd $DEVICE_DIR && LD_LIBRARY_PATH=. ./yymw_pub \
           --connect tcp/127.0.0.1:$PORT --shm $SHM_MODE --size $PAYLOAD_SIZE \
           > pub.log 2>&1" || true

wait "$SUB_PID" || true

echo "=== PUB ==="
adb shell "tail -1 $DEVICE_DIR/pub.log"
echo "=== SUB ==="
adb shell "head -2 $DEVICE_DIR/sub.log; tail -1 $DEVICE_DIR/sub.log"
