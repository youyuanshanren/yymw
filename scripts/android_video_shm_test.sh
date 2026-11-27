#!/usr/bin/env bash
# ======================================================================
# Android 1 发 2 收视频帧 SHM 测试
#
# 默认发送 100 帧 × 1 MB = 100 MB，两个订阅端各自校验帧内容，
# 并观测共享内存段 refcount（期望 2 或 3）。
#
# 用法：
#   ./scripts/android_video_shm_test.sh
#   FRAMES=50 FRAME_SIZE=2097152 PORT=17481 ./scripts/android_video_shm_test.sh
# ======================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"

NDK="${ANDROID_NDK_HOME:-/home/wangyongliang/android/ndk/android-ndk-r27d}"
PICO_ROOT="${YYMW_ZENOH_PICO_ROOT:-$(cd "$ROOT/../middleware/build/android_src/out_arm64_multicast/install" && pwd)}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-android}"
DEVICE_DIR="${DEVICE_DIR:-/data/local/tmp/yymw_video}"

PORT="${PORT:-17480}"
FRAME_SIZE="${FRAME_SIZE:-1048576}"
FRAMES="${FRAMES:-100}"
GRACE_MS="${GRACE_MS:-3000}"
BURST="${BURST:-1}"
GAP_MS="${GAP_MS:-20}"
TIMEOUT="${TIMEOUT:-40}"
MAX_CHUNK="${MAX_CHUNK:-33554432}"
SEGMENT_SIZE="${SEGMENT_SIZE:-67108864}"

ALLOC="${ALLOC:-oneshot}"
POOL_SLOT_SIZE="${POOL_SLOT_SIZE:-0}"
POOL_SLOT_COUNT="${POOL_SLOT_COUNT:-8}"
POOL_WAIT_MS="${POOL_WAIT_MS:-1000}"
POOL_GRACE_MS="${POOL_GRACE_MS:-200}"

POOL_ARGS="--alloc $ALLOC --pool-slot-count $POOL_SLOT_COUNT --pool-wait-ms $POOL_WAIT_MS --pool-grace-ms $POOL_GRACE_MS"
if [[ "$POOL_SLOT_SIZE" -gt 0 ]]; then
    POOL_ARGS="$POOL_ARGS --pool-slot-size $POOL_SLOT_SIZE"
fi

[[ -x "$BUILD_DIR/output/bin/yymw_video_pub" ]] || {
    echo "missing $BUILD_DIR/output/bin/yymw_video_pub; build build-android first"
    exit 1
}

adb shell mkdir -p "$DEVICE_DIR"
adb push \
    "$BUILD_DIR/output/bin/yymw_video_pub" \
    "$BUILD_DIR/output/bin/yymw_video_sub" \
    "$BUILD_DIR/output/lib/libyymw.so" \
    "$PICO_ROOT/lib/libzenohpico.so" \
    "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" \
    "$DEVICE_DIR/" >/dev/null
adb shell chmod 755 "$DEVICE_DIR/yymw_video_pub" "$DEVICE_DIR/yymw_video_sub"

# 发布端先启动并监听，5 s 后开始发送
adb shell "cd $DEVICE_DIR && LD_LIBRARY_PATH=. ./yymw_video_pub \
           --listen tcp/127.0.0.1:$PORT \
           --frame-size $FRAME_SIZE --frames $FRAMES \
           --burst $BURST --gap-ms $GAP_MS \
           --max-chunk $MAX_CHUNK --segment-size $SEGMENT_SIZE \
           $POOL_ARGS \
           --start-delay-ms 5000 --hold-ms 15000 --grace-ms $GRACE_MS \
           > pub.log 2>&1" &
PUB_PID=$!

sleep 1

adb shell "cd $DEVICE_DIR && LD_LIBRARY_PATH=. ./yymw_video_sub \
           --connect tcp/127.0.0.1:$PORT --name video-sub-1 \
           --expect $FRAMES --timeout $TIMEOUT --grace-ms $GRACE_MS \
           --max-chunk $MAX_CHUNK --segment-size $SEGMENT_SIZE \
           $POOL_ARGS \
           > sub1.log 2>&1" &
SUB1_PID=$!

adb shell "cd $DEVICE_DIR && LD_LIBRARY_PATH=. ./yymw_video_sub \
           --connect tcp/127.0.0.1:$PORT --name video-sub-2 \
           --expect $FRAMES --timeout $TIMEOUT --grace-ms $GRACE_MS \
           --max-chunk $MAX_CHUNK --segment-size $SEGMENT_SIZE \
           $POOL_ARGS \
           > sub2.log 2>&1" &
SUB2_PID=$!

wait "$SUB1_PID" || true
wait "$SUB2_PID" || true
wait "$PUB_PID" || true

echo "=== PUB ==="
adb shell "cat $DEVICE_DIR/pub.log"
echo "=== SUB1 ==="
adb shell "cat $DEVICE_DIR/sub1.log"
echo "=== SUB2 ==="
adb shell "cat $DEVICE_DIR/sub2.log"

PASS=1
for N in 1 2; do
    if ! adb shell "grep -q 'received=$FRAMES shm=$FRAMES verify_fail=0 attach_fail=0' $DEVICE_DIR/sub$N.log"; then
        PASS=0
    fi
done
if ! adb shell "grep -q 'published=$FRAMES shm=$FRAMES alloc_fail=0' $DEVICE_DIR/pub.log"; then
    PASS=0
fi

if [[ "$PASS" -eq 1 ]]; then
    echo "VIDEO SHM TEST: PASS"
else
    echo "VIDEO SHM TEST: FAIL"
    exit 1
fi
