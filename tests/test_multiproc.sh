#!/usr/bin/env bash
# ======================================================================
# 双进程 SHM 冒烟测试
#
# 用法：
#   ./test_multiproc.sh <bin_dir> [connect_endpoint]
#
# 例：
#   ./test_multiproc.sh ../build/output/bin tcp/127.0.0.1:17447
# ======================================================================
set -euo pipefail

BIN_DIR="${1:-../build/output/bin}"
ENDPOINT="${2:-}"

PUB="${BIN_DIR}/yymw_pub"
SUB="${BIN_DIR}/yymw_sub"

[[ -x "${PUB}" ]] || { echo "missing ${PUB}"; exit 1; }
[[ -x "${SUB}" ]] || { echo "missing ${SUB}"; exit 1; }

if [[ -n "${ENDPOINT}" ]]; then
    "${SUB}" "${ENDPOINT}" > sub.log 2>&1 &
else
    "${SUB}" > sub.log 2>&1 &
fi
SUB_PID=$!
trap 'kill ${SUB_PID} 2>/dev/null || true' EXIT

sleep 1

if [[ -n "${ENDPOINT}" ]]; then
    "${PUB}" "${ENDPOINT}" | tee pub.log
else
    "${PUB}" | tee pub.log
fi

sleep 1
kill "${SUB_PID}" 2>/dev/null || true
wait "${SUB_PID}" 2>/dev/null || true

echo "--- sub.log ---"
cat sub.log

grep -q "recv" sub.log || { echo "FAIL: no message received"; exit 1; }
echo "test_multiproc: PASS"
