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

#if YYMW_PLATFORM_WINDOWS
/************************************************************************
 * @brief   创建 Win32 共享内存 Provider（CreateFileMapping / MapViewOfFile 命名映射对象）
 * @return  返回 ProviderPtr
 * **********************************************************************
 * @remarks
 * Win32 命名映射对象；同一会话内按名字 attach，没有 fd 传递通道。
 ************************************************************************/
ProviderPtr make_win32_provider();

/************************************************************************
 * @brief   创建 Win32 共享内存 Attacher（按名字 attach 命名映射对象）
 * @return  返回 AttacherPtr
 * **********************************************************************
 * @remarks
 * 与 make_win32_provider 使用同一 Win32 命名映射对象机制。
 ************************************************************************/
AttacherPtr make_win32_attacher();
#elif YYMW_PLATFORM_QNX
/************************************************************************
 * @brief   创建 QNX POSIX 共享内存 Provider（/dev/shmem，协议号 QnxPosix）
 * @return  返回 ProviderPtr
 * **********************************************************************
 * @remarks
 * 基于 QNX POSIX shm（/dev/shmem），协议号 QnxPosix，与 Linux 端 Posix 区分。
 ************************************************************************/
ProviderPtr make_qnx_posix_provider();

/************************************************************************
 * @brief   创建 QNX POSIX 共享内存 Attacher
 * @return  返回 AttacherPtr
 * **********************************************************************
 * @remarks
 * 与 make_qnx_posix_provider 使用同一 QNX POSIX shm 机制。
 ************************************************************************/
AttacherPtr make_qnx_posix_attacher();

/************************************************************************
 * @brief   创建 QNX typed memory Provider（posix_typed_mem_open + MAP_PHYS，物理连续内存）
 * @return  返回 ProviderPtr
 * **********************************************************************
 * @remarks
 * 需要 ProviderConfig.device 指定 typed path（如 /dev/mem/ram/contig-64M），
 * 且 segment_size 与区域实际大小一致；由 Registry 按开关注册。
 ************************************************************************/
ProviderPtr make_qnx_typed_provider();

/************************************************************************
 * @brief   创建 QNX typed memory Attacher
 * @return  返回 AttacherPtr
 * **********************************************************************
 * @remarks
 * 与 make_qnx_typed_provider 使用同一 QNX typed memory 机制。
 ************************************************************************/
AttacherPtr make_qnx_typed_attacher();
#else
/************************************************************************
 * @brief   创建 POSIX 共享内存 Provider（shm_open + mmap）
 * @return  返回 ProviderPtr
 * **********************************************************************
 * @remarks
 * POSIX shm：适用于 Linux / macOS / 其它 POSIX 平台。
 ************************************************************************/
ProviderPtr make_posix_provider();

/************************************************************************
 * @brief   创建 POSIX 共享内存 Attacher
 * @return  返回 AttacherPtr
 * **********************************************************************
 * @remarks
 * 与 make_posix_provider 使用同一 POSIX shm 机制。
 ************************************************************************/
AttacherPtr make_posix_attacher();
#endif

#if YYMW_PLATFORM_ANDROID
/************************************************************************
 * @brief   创建 Android ashmem 共享内存 Provider
 * @return  返回 ProviderPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
ProviderPtr make_ashmem_provider();

/************************************************************************
 * @brief   创建 Android ashmem 共享内存 Attacher
 * @return  返回 AttacherPtr
 * **********************************************************************
 * @remarks
 ************************************************************************/
AttacherPtr make_ashmem_attacher();
#endif

#if !YYMW_PLATFORM_WINDOWS && !YYMW_PLATFORM_QNX
/************************************************************************
 * @brief   创建 dmabuf（dma-heap）共享内存 Provider
 * @return  返回 ProviderPtr
 * **********************************************************************
 * @remarks
 * Linux 内核机制，Android（Linux 内核）同样可用。分配端从 dma-heap 堆节点
 * 分配 dmabuf，或接管外部 gralloc/AHardwareBuffer 的 native fd。
 ************************************************************************/
ProviderPtr make_dmabuf_provider();

/************************************************************************
 * @brief   创建 dmabuf（dma-heap）共享内存 Attacher
 * @return  返回 AttacherPtr
 * **********************************************************************
 * @remarks
 * dmabuf fd 经 FdChannel 透传，可直接交硬件零拷贝。
 ************************************************************************/
AttacherPtr make_dmabuf_attacher();
#endif

}  // namespace yyshm
