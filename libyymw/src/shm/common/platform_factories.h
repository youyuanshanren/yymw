/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   各平台实现工厂（定义在对应的 .cpp 中）
 * @file    platform_factories.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include "yymw/platform.h"
#include "yyshm/attacher.h"
#include "yyshm/provider.h"

namespace yyshm {

// 各平台实现工厂（定义在对应的 .cpp 中）

#if YYMW_PLATFORM_WINDOWS
// Win32 命名映射对象（CreateFileMapping / MapViewOfFile）。
// 同一会话内按名字 attach；没有 fd 传递通道。
/************************************************************************
 * @brief   make win32 provider
 * @return  ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_win32_provider();
/************************************************************************
 * @brief   make win32 attacher
 * @return  AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_win32_attacher();
#elif YYMW_PLATFORM_QNX
// QNX POSIX shm（/dev/shmem），协议号 QnxPosix，与 Linux 端 Posix 区分
/************************************************************************
 * @brief   make qnx posix provider
 * @return  ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_qnx_posix_provider();
/************************************************************************
 * @brief   make qnx posix attacher
 * @return  AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_qnx_posix_attacher();

// QNX typed memory（posix_typed_mem_open + MAP_PHYS，物理连续内存）。
// 需要 ProviderConfig.device 指定 typed path（如 /dev/mem/ram/contig-64M），
// 且 segment_size 与区域实际大小一致；由 Registry 按开关注册。
/************************************************************************
 * @brief   make qnx typed provider
 * @return  ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_qnx_typed_provider();
/************************************************************************
 * @brief   make qnx typed attacher
 * @return  AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_qnx_typed_attacher();
#else
// POSIX shm（shm_open + mmap）：Linux / macOS / 其它 POSIX
/************************************************************************
 * @brief   make posix provider
 * @return  ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_posix_provider();
/************************************************************************
 * @brief   make posix attacher
 * @return  AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_posix_attacher();
#endif

#if YYMW_PLATFORM_ANDROID
/************************************************************************
 * @brief   make ashmem provider
 * @return  ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_ashmem_provider();
/************************************************************************
 * @brief   make ashmem attacher
 * @return  AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_ashmem_attacher();
#endif

#if !YYMW_PLATFORM_WINDOWS && !YYMW_PLATFORM_QNX
// dmabuf（dma-heap）：Linux 内核机制，Android（Linux 内核）同样可用。
// 分配端从 dma-heap 堆节点分配 dmabuf，或接管外部 gralloc/AHardwareBuffer
// 的 native fd；fd 经 FdChannel 透传，可直接交硬件零拷贝。
/************************************************************************
 * @brief   make dmabuf provider
 * @return  ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_dmabuf_provider();
/************************************************************************
 * @brief   make dmabuf attacher
 * @return  AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_dmabuf_attacher();
#endif

}  // namespace yyshm
