#pragma once

#include "yyshm/attacher.h"
#include "yyshm/provider.h"

namespace yyshm {

// 各平台实现工厂（定义在对应的 .cpp 中）
ProviderPtr make_posix_provider();
AttacherPtr make_posix_attacher();

#if defined( __ANDROID__ )
ProviderPtr make_ashmem_provider();
AttacherPtr make_ashmem_attacher();
#endif

// dmabuf（dma-heap）：Linux 内核机制，Android（Linux 内核）同样可用。
// 分配端从 dma-heap 堆节点分配 dmabuf，或接管外部 gralloc/AHardwareBuffer
// 的 native fd；fd 经 FdChannel 透传，可直接交硬件零拷贝。
ProviderPtr make_dmabuf_provider();
AttacherPtr make_dmabuf_attacher();

#if defined( __QNX__ )
// QNX POSIX shm（/dev/shmem），协议号 QnxPosix，与 Linux 端 Posix 区分
ProviderPtr make_qnx_posix_provider();
AttacherPtr make_qnx_posix_attacher();

// QNX typed memory（posix_typed_mem_open + MAP_PHYS，物理连续内存）。
// 需要 ProviderConfig.device 指定 typed path（如 /dev/mem/ram/contig-64M），
// 且 segment_size 与区域实际大小一致；由 Registry 按开关注册。
ProviderPtr make_qnx_typed_provider();
AttacherPtr make_qnx_typed_attacher();
#endif

}  // namespace yyshm
