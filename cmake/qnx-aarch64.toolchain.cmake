# ======================================================================
# QNX 7.1 SDP aarch64 交叉编译工具链
#
# 使用前必须先加载 QNX 环境变量（QNX_HOST / QNX_TARGET）：
#   source /mnt/hdd_data/03-Project/00-toolchain/qnx710_hqx4560_es11/qnxsdp-env.sh
# 或直接使用 scripts/build_qnx.sh（自动加载）。
#
# 参考 xms_service/lk2a_8775_meter/scripts/buildQnx.sh 的工具链配置。
# ======================================================================

set(CMAKE_SYSTEM_NAME QNX)
set(CMAKE_SYSTEM_PROCESSOR aarch64le)

set(CMAKE_C_COMPILER   qcc)
set(CMAKE_CXX_COMPILER q++)

# qcc/q++ 的目标变体（-V<target>）：
#   gcc_ntoaarch64le       默认（Dinkum C++ 库）
#   gcc_ntoaarch64le_gpp   GNU libstdc++（C++17 完整支持，本工程使用）
#   gcc_ntoaarch64le_cxx   Dinkum 完整 C++ 库
set(CMAKE_C_COMPILER_TARGET   gcc_ntoaarch64le)
set(CMAKE_CXX_COMPILER_TARGET gcc_ntoaarch64le_gpp)

# 供代码/脚本判断 QNX 平台（CMake 在 SystemName=QNX 时自动置位，
# 这里显式兜底，防止旧版本 CMake 行为差异）
set(QNX 1)

# 交叉编译时不探测目标机运行时
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
