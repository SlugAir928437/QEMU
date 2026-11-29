/* Linux/Android 平台垫片：时基与 I-cache 维护。
   引擎内部的时间单位是 24 MHz tick，见 compat/mach/mach_time.h 的说明。 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv: HV_CLOCK_CAL */
#include <time.h>     /* clock_gettime: 启动自校准 */
#include <unistd.h>   /* usleep: 启动自校准 */
#include <sys/mman.h>

#include "TargetConditionals.h"

#define HV_TICK_HZ 24000000ull

static uint64_t host_cntfrq = 1;   /* CNTFRQ_EL0，启动时读一次 */
static uint64_t to24_mult = 1;     /* 24e6 << 32 / cntfrq */
static uint32_t to24_shift = 32;

/* Darwin 的 commpage：core/translate.c 在【翻译时】读 0xfffffc090 的一个字节，
   据此决定 guest 的 CNTVCT 读指令该展开成"原生 mrs + 加一个偏移"还是走 helper。
   这个地址在 Linux 上没人映射，读它就是 SIGSEGV——第一次跑内核时炸的正是这里。

   这里在 0xfffffc000 铺一页零页，于是那个字节读到 0，translate_counter 走
   "return 0"（不内联），指令落到通用 MRS helper，helper 再走 hv_counter()
   → mach_absolute_time() → 我们换算到 24 MHz 的实现。数值口径完全一致，
   代价是每次读计数器多一次 helper 调用（Linux 里主要是 sched_clock/delay，
   不在最热路径上）。原树一个字都不用改。 */
#define HV_COMMPAGE_SHIM_PA 0xfffffc000ull
#define HV_COMMPAGE_SHIM_SZ 0x1000ull

static void map_commpage_shim(void) {
    void *want = (void *)(uintptr_t)HV_COMMPAGE_SHIM_PA;
    void *p = mmap(want, HV_COMMPAGE_SHIM_SZ, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != want) {
        if (p != MAP_FAILED) munmap(p, HV_COMMPAGE_SHIM_SZ);
        p = mmap(want, HV_COMMPAGE_SHIM_SZ, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    }
    if (p != want)
        fprintf(stderr, "hv-linux: warning: cannot map the commpage shim at %#llx; "
                        "guest counter reads will fault while translating\n",
                (unsigned long long)HV_COMMPAGE_SHIM_PA);
}

/*
 * 启动自校准：分别量"裸计数器速率"和"引擎时间域速率"。
 *
 * 为什么必须量两个而不是一个（第一版这里量错了）：
 *   第一版只测裸 cntvct_el0，得到 12.986 MHz，而 HV_TICK_HZ 是 24 MHz，
 *   于是打印出 "dilution=1.8481x"。这是错的——代码里 to24_mult 就是
 *   24e6<<32/13e6，hv_host_ticks_24mhz() 已经把 13 MHz 换算到 24 MHz 域。
 *   直接比"假设值/原始频率"漏掉了换算这一步，得出的不是稀释。
 *
 * 正确的判据是：hv_host_ticks_24mhz() 的增速是否为 24e6/秒。
 *   engine_ticks/秒 ≈ 24e6  → 换算正确，19.2 假设不成立，另找原因
 *   engine_ticks/秒 ≈ 13e6  → 换算没生效，时间域被稀释 1.85 倍
 *   engine_ticks/秒 ≈ 62.5e6 → 换算了两次
 *
 * 三个数并排打出来，谁也不糊涂：
 *   raw = 裸 cntvct 速率（设备真实晶振）
 *   frq = 内核报告的 CNTFRQ_EL0
 *   eng = 引擎时间域的真实速率（这个才是 guest 看到的时间）
 */
uint64_t hv_host_ticks_24mhz(void);   /* 定义在本文件下方：非 static，勿加 */

static void calibrate_report(void) {
    struct timespec a, b;
    uint64_t r0, r1, e0, e1;
    double host_ns, raw_hz, eng_hz;

    if (!getenv("HV_CLOCK_CAL")) {
        return;
    }
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(r0));
    e0 = hv_host_ticks_24mhz();
    clock_gettime(CLOCK_MONOTONIC, &a);
    usleep(50000);                 /* 50 ms：长到足以压过读抖动 */
    clock_gettime(CLOCK_MONOTONIC, &b);
    e1 = hv_host_ticks_24mhz();
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(r1));

    host_ns = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
    if (host_ns <= 0) {
        return;
    }
    raw_hz = (double)(r1 - r0) * 1e9 / host_ns;
    eng_hz = (double)(e1 - e0) * 1e9 / host_ns;

    fprintf(stderr,
            "hv-clock: raw_cntvct=%.0f Hz | cntfrq_el0=%llu Hz | "
            "engine_domain=%.0f Hz (want %llu) | ratio=%.4f\n",
            raw_hz, (unsigned long long)host_cntfrq, eng_hz,
            (unsigned long long)HV_TICK_HZ,
            eng_hz > 0 ? (double)HV_TICK_HZ / eng_hz : 0.0);
}

__attribute__((constructor)) static void hv_plat_init(void) {
    map_commpage_shim();
    uint64_t frq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (frq == 0) frq = HV_TICK_HZ;
    host_cntfrq = frq;
    if (frq == HV_TICK_HZ) {
        to24_mult = 1;
        to24_shift = 0;
    } else {
        /* 24e6/cntfrq 的定点表示：cntfrq 是 13/19.2/25/50 MHz 这类值，
           32 位小数足够，误差远低于 1 tick/秒。 */
        to24_mult = (HV_TICK_HZ << 32) / frq;
        to24_shift = 32;
    }
    calibrate_report();
}

uint64_t hv_host_ticks_24mhz(void) {
    uint64_t c;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(c));
    if (to24_shift == 0) return c;
    return (uint64_t)(((__uint128_t)c * (__uint128_t)to24_mult) >> to24_shift);
}

uint64_t hv_host_cntfrq(void) { return host_cntfrq; }

void sys_icache_invalidate(void *start, size_t len) {
    __builtin___clear_cache((char *)start, (char *)start + len);
}
