/* Darwin 专有的 pthread 扩展，Linux 上没有：
   pthread_cond_timedwait_relative_np(cv, mu, rel) 等"相对超时"。
   dispatch.c 用它来实现 WFI 的等待。这里用 CLOCK_REALTIME 的绝对死线
   还原同样的语义（默认 cond 变量就是 REALTIME 时钟）。 */
#ifndef HV_POSIX_COMPAT_H
#define HV_POSIX_COMPAT_H

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

/* Darwin 的 F_BARRIERFSYNC：带屏障的写盘。Linux 上最接近的是 fdatasync，
   而 disk.c 里本来就是用 fcntl 调的，这里改指到一条等价路径。 */
#ifndef F_BARRIERFSYNC
#define F_BARRIERFSYNC (-2)
static inline int hv_fcntl_barrier(int fd) { return fdatasync(fd); }
#endif

static inline int hv_cond_timedwait_relative(pthread_cond_t *cv, pthread_mutex_t *mu,
                                             const struct timespec *rel) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct timespec abs;
    abs.tv_sec = now.tv_sec + rel->tv_sec;
    abs.tv_nsec = now.tv_nsec + rel->tv_nsec;
    if (abs.tv_nsec >= 1000000000L) { abs.tv_sec++; abs.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(cv, mu, &abs);
}
#define pthread_cond_timedwait_relative_np(cv, mu, rel) hv_cond_timedwait_relative((cv), (mu), (rel))

/*
 * bionic 只在 __ANDROID_API__ >= 30 的 <sys/mman.h> 里声明 memfd_create()；
 * 本工程按 API 24 编译，直接调用会变成隐式声明（C99 下是错误）。
 * kernel 入口一直可用，这里补一个同语义的静态内联垫片。
 * MFD_* 常量在 API 24 的 <sys/mman.h> 里也没有，需要 <linux/memfd.h>。
 */
#if defined(__ANDROID__)
#include <linux/memfd.h>
#include <sys/syscall.h>
#if !defined(__ANDROID_API__) || (__ANDROID_API__ < 30)
static inline int hv_compat_memfd_create(const char *name, unsigned int flags)
{
#ifdef __NR_memfd_create
    return (int)syscall(__NR_memfd_create, name, flags);
#else
    errno = ENOSYS;
    return -1;
#endif
}
#define memfd_create hv_compat_memfd_create
#endif
#endif

#endif
