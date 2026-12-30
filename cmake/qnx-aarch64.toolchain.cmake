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

# qcc/q++ 的目标变体（-V<target>，QNX 7.1 实测）：
#   gcc_ntoaarch64le       默认 C++ 运行时为 LLVM libc++（NEEDED libc++.so.1，
#                          符号命名空间 std::__1）——与 QNX 版 OpenCV/Qt6/QCX 一致
#   gcc_ntoaarch64le_cxx   同样链接 libc++.so.1
#   gcc_ntoaarch64le_gpp   GNU libstdc++（NEEDED libstdc++.so.6，
#                          符号命名空间 std::__cxx11），仅用于纯 GNU 工具链闭包
# 注意：同一进程内跨库传递 C++ 类型的所有库必须使用同一 ABI。hs_common_v1 的
# QNX 预编生态（OpenCV 4.9/Qt6/QCX）均为 libc++，故本工程默认翻转为 libc++。
set(CMAKE_C_COMPILER_TARGET   gcc_ntoaarch64le)
set(CMAKE_CXX_COMPILER_TARGET gcc_ntoaarch64le)

# 供代码/脚本判断 QNX 平台（CMake 在 SystemName=QNX 时自动置位，
# 这里显式兜底，防止旧版本 CMake 行为差异）
set(QNX 1)

# 交叉编译时不探测目标机运行时
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
