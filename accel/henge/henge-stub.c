/*
 * Henge accelerator stubs
 *
 * Target-independent system code (libsystem, libsystem_<arch>) may call the
 * henge entry points behind henge_enabled() / henge_gic_taps_active().  For
 * targets that do not link the accelerator those references still have to
 * resolve, exactly like kvm-stub.c provides kvm_allowed.
 *
 * This file is added to specific_ss with `when: 'CONFIG_HENGE', if_false`, so
 * a given target archive contains either the real accel objects or this one --
 * never both.  (Putting it in accel/stubs, i.e. libqemuutil.a, made the linker
 * pull the stub first and then collide with the real definitions coming from
 * the --whole-archive of libqemu-<target>.a.)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/henge-accel.h"
#include "system/henge-engine.h"

bool henge_allowed;
unsigned henge_trace;

struct HvMachine *henge_accel_machine(void)
{
    return NULL;
}

uint64_t hv_engine_dma_written_mr(MemoryRegion *mr, uint64_t off, uint64_t len)
{
    (void)mr;
    (void)off;
    (void)len;
    return 0;
}

void hv_engine_dma_written(HvMachine *m, uint64_t pa, uint64_t len)
{
    (void)m;
    (void)pa;
    (void)len;
}

void henge_irq_report(CPUState *cs, int *irq, int *fiq)
{
    (void)cs;
    *irq = -1;
    *fiq = -1;
}

int hv_engine_get_irq(HvCpu *cpu, int fiq)
{
    (void)cpu;
    (void)fiq;
    return 0;
}

void hv_engine_get_cpu_state(HvCpu *cpu, uint64_t *pc, uint64_t *daif,
                             uint64_t *el)
{
    (void)cpu;
    *pc = 0;
    *daif = 0;
    *el = 0;
}

int henge_gic_taps_active(void)
{
    return 0;
}

void henge_shadow_spi(int intid, int level)
{
    (void)intid;
    (void)level;
}

void henge_shadow_ppi(int cpu, int intid, int level)
{
    (void)cpu;
    (void)intid;
    (void)level;
}

void henge_shadow_dist(uint64_t off, uint64_t v, unsigned size)
{
    (void)off;
    (void)v;
    (void)size;
}

void henge_shadow_redist(int cpu, int kind, uint64_t off, uint64_t v,
                         unsigned size)
{
    (void)cpu;
    (void)kind;
    (void)off;
    (void)v;
    (void)size;
}

void henge_shadow_inflight_done(void)
{
}

void henge_shadow_its_mmio(uint64_t off, uint64_t v, unsigned size)
{
    (void)off;
    (void)v;
    (void)size;
}

void henge_shadow_its_msi(uint32_t devid, uint32_t eventid)
{
    (void)devid;
    (void)eventid;
}

void henge_debug_dump_code(int cpu_index)
{
    (void)cpu_index;
}

void henge_engine_pc_daif(int cpu_index, uint64_t *pc, uint64_t *daif)
{
    (void)cpu_index;
    if (pc) {
        *pc = 0;
    }
    if (daif) {
        *daif = 0;
    }
}
