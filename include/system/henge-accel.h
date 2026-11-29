/*
 * Henge accelerator - public interface
 *
 * Same shape as include/system/nitro-accel.h: a global "allowed" flag plus a
 * predicate, because (unlike i386/riscv/ppc) ARM has no per-target
 * AccelCPUClass -- target/arm/cpu.c branches on kvm_enabled()/tcg_enabled()/
 * hvf_enabled() instead, so we add henge_enabled() to that set.
 *
 * Why "henge" and not "hv": QEMU already ships "hvf" (macOS
 * Hypervisor.framework, also an accelerator) and "hv-balloon" (a device).
 * Three things starting with "hv" on one command line is a support-ticket
 * generator.  The engine's own symbols keep their hv_ prefix; only the
 * QEMU-side naming is henge.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SYSTEM_HENGE_ACCEL_H
#define SYSTEM_HENGE_ACCEL_H

#include "qemu/accel.h"

/*
 * Same shape as include/system/hvf.h, and for a reason that only shows up at
 * build time: scripts/make-config-poison.sh generates a #pragma GCC poison for
 * EVERY #define CONFIG_* in the per-target config headers, and config-poison.h
 * is force-included into common code.  So a plain `#ifdef CONFIG_HENGE` here
 * is "attempt to use poisoned CONFIG_HENGE" in every translation unit that is
 * not per-target.  The COMPILING_PER_TARGET dance is how hvf.h and kvm.h get
 * around the same thing: per-target TUs see the real switch, common TUs get
 * the "not possible" answer without ever naming the poisoned identifier.
 */
#ifdef COMPILING_PER_TARGET
# ifdef CONFIG_HENGE
#  define CONFIG_HENGE_IS_POSSIBLE
# endif
#else
# define CONFIG_HENGE_IS_POSSIBLE
#endif

#ifdef CONFIG_HENGE_IS_POSSIBLE
extern bool henge_allowed;

static inline bool henge_enabled(void)
{
    return henge_allowed;
}
#else
static inline bool henge_enabled(void)
{
    return false;
}
#endif

/*
 * Diagnostics, as one switch instead of thirteen getenv() calls.
 *
 * Every getenv() in a hot path is a string comparison on every hit; the first
 * version of this file had one per seam, which is the wrong shape twice over
 * (cost where it is least affordable, and no way to see two channels at once).
 * -accel henge,trace=ram,sysreg,irq turns them on by name; nothing is checked
 * unless a channel is set.
 *
 * What each channel is for:
 *   ram     the PA->host mirror QEMU feeds us (and the reset re-mirror)
 *   sysreg  every MRS/MSR handed to QEMU's cp_regs, with the answer
 *   irq     level changes copied onto the engine's two input lines
 *   psci    every HVC/SMC dispatched into QEMU's conduit
 *   timer   CNTFRQ and the epoch calibration
 *   env     architectural state pushed into an HvCpu
 *   dma     writes to guest RAM that did not come from the CPU
 *   mmio    device accesses as the engine saw them (pa, width, value, PC)
 *   all     the above
 */
enum {
    HENGE_TRACE_RAM    = 1 << 0,
    HENGE_TRACE_SYSREG = 1 << 1,
    HENGE_TRACE_IRQ    = 1 << 2,
    HENGE_TRACE_PSCI   = 1 << 3,
    HENGE_TRACE_TIMER  = 1 << 4,
    HENGE_TRACE_ENV    = 1 << 5,
    HENGE_TRACE_DMA    = 1 << 6,
    /*
     * mmio: the address, width, value and guest PC of every access the engine
     * passed to a device.  Its purpose is to answer "is the guest looping on
     * one instruction or is the engine replaying a stale store", which no
     * device-side trace can distinguish -- QEMU only ever sees the value it
     * was handed, not the PC that produced it.
     */
    HENGE_TRACE_MMIO   = 1 << 7,
};

extern unsigned henge_trace;

/* True if any channel in @mask is on.  A single test when tracing is off. */
static inline bool henge_tracing(unsigned mask)
{
    return henge_trace & mask;
}

#define TYPE_HENGE_ACCEL ACCEL_CLASS_NAME("henge")

/* The engine machine this accelerator owns; NULL before init_machine ran. */
struct HvMachine;
struct HvMachine *henge_accel_machine(void);

/*
 * Tell the engine that a device wrote guest RAM through a host pointer.
 *
 * The caller uses QEMU's own memory_region_from_host() (what
 * address_space_unmap() already computed) to learn which MemoryRegion the
 * pointer belongs to and the offset inside it, then hands both here.  The GPA
 * base of that MemoryRegion was recorded when the region was mirrored.
 *
 * Nothing here walks pointer ranges by hand.  Both of the earlier attempts were
 * wrong for memfd-backed RAM: the engine's own table scan (host range) and
 * rb->offset + rb_off (a memory backend creates its RAMBlock at offset 0 while
 * the machine RAM aliases it at 0x40000000), so both computed a GPA of 0.
 *
 * Return: number of bytes covered (0 if the pointer was not guest RAM).
 */
uint64_t hv_engine_dma_written_mr(MemoryRegion *mr, uint64_t off, uint64_t len);

typedef struct HengeAccelState HengeAccelState;
DECLARE_INSTANCE_CHECKER(HengeAccelState, HENGE_ACCEL, TYPE_HENGE_ACCEL)

#endif /* SYSTEM_HENGE_ACCEL_H */
