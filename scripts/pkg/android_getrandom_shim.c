// =====================================================================
// getrandom 兼容垫片（仅 Android API < 28）
//
// zenoh-pico 预编译静态库（libzenohpico.a）的 system.c 直接调用
// getrandom(2)；bionic 从 API 28 才导出该符号。xms App 受 QNN 限制
// 必须保持 minSdk 24，静态链入时会在链接期报 undefined symbol。
//
// 这里补一个同名实现：优先走 syscall（Linux 3.17+），ENOSYS 时回退
// /dev/urandom。板端（Android 12+）实际都命中 syscall 快路径。
// API >= 28 时本文件编译为空，链接 libc 原生实现。
// =====================================================================
#if defined(__ANDROID__) && defined(__ANDROID_API__) && __ANDROID_API__ < 28

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef GRND_NONBLOCK
#define GRND_NONBLOCK 0x0001
#endif
#ifndef GRND_RANDOM
#define GRND_RANDOM 0x0002
#endif

ssize_t getrandom(void* buf, size_t buflen, unsigned int flags)
{
#if defined(__NR_getrandom)
    ssize_t ret = syscall(__NR_getrandom, buf, buflen, flags);
    if (ret >= 0 || errno != ENOSYS)
        return ret;
#endif
    /* 老内核回退：读 /dev/urandom（忽略 GRND_RANDOM，语义近似） */
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f)
    {
        errno = ENOSYS;
        return -1;
    }
    size_t n = fread(buf, 1, buflen, f);
    fclose(f);
    if (n == 0 && buflen > 0)
    {
        if (flags & GRND_NONBLOCK)
        {
            errno = EAGAIN;
            return -1;
        }
        errno = EIO;
        return -1;
    }
    return (ssize_t)n;
}

#endif  // __ANDROID_API__ < 28
