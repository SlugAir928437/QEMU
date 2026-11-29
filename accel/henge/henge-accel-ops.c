/*
 * Henge accelerator: AccelOpsClass side (the vCPU thread)
 *
 * The lock order is copied from accel/tcg/tcg-accel-ops-mttcg.c, and that is
 * the whole point: QEMU's BQL is a global lock, but MTTCG deliberately drops
 * it around execution:
 *
 *     bql_unlock();
 *     r = tcg_cpu_exec(cpu);
 *     bql_lock();
 *
 * Our engine is itself multi-threaded (one thread per vCPU, each with its own
 * TLB), so holding the BQL while running would serialize SMP down to one core.
 * Dropping it is safe for the same reason it is safe for MTTCG: everything the
 * engine touches during execution is either guest RAM (whose host pointer we
 * mirrored) or its own state, and every QEMU-side change of memory layout takes
 * the BQL and notifies our MemoryListener, which flushes the engine's TLB.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/guest-random.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "accel/accel-cpu-ops.h"
#include "system/cpus.h"

void henge_gicv2_dump_state(int cpu);
static int64_t henge_ev_ts[8];   /* O1 置线时刻，wake_late 的起点 */
void henge_seam_dump(void);
#include "system/runstate.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "hw/core/cpu.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-features.h"
#include "system/henge-accel.h"
#include "system/henge-engine.h"
#include "exec/cpu-interrupt.h"

/* The engine's per-CPU array is HV_MAX_CPUS entries; mirror that bound here
 * rather than including the engine's cpu.h into a QEMU translation unit. */
#define HV_MAX_CPUS_SHIM 8

/*
 * HvCpu -> CPUState, by engine index, so the read-through hook can get from
 * what the engine hands it to the flag QEMU owns.
 *
 * Written once per vCPU before its thread starts (see henge_engine_register_cpu
 * below) and only read afterwards, so the pointer needs no lock; the
 * interrupt_request it dereferences is atomic.
 */
#define HENGE_SEAM_MAX_VCPUS 8
static CPUState *henge_seam_cs[HENGE_SEAM_MAX_VCPUS];

/*
 * The interrupt level, from the owner.  See machine.h irq_line_get for the full
 * argument; the short form is:
 *
 *   ARM clears CPU_INTERRUPT_HARD only in arm_cpu_set_irq() when the GIC drops
 *   the line -- the delivery path does not clear it.  Under TCG both run on the
 *   vCPU thread so the flag is always current.  Under henge delivery happens
 *   inside the engine, so any copied level can be stale, and a stale 1 on a
 *   level-triggered line is indistinguishable from a pending interrupt: WFI
 *   completes instantly, arm_cpu_has_work() stays true, the vCPU never parks and
 *   the guest spins in cpu_do_idle() at ~100% host CPU.
 *
 * Reading the flag here is MTTCG's own model: reader and writer are different
 * threads there too (vCPU vs iothread), and nobody claims the reader holds a
 * private copy.  qatomic_read is the same acquire load cpu_handle_interrupt()
 * performs at every TB boundary.
 */
void henge_qemu_kick_cpu(int ci)
{
    CPUState *cs = ci >= 0 ? qemu_get_cpu(ci) : NULL;
    /* Only a parked vCPU needs the kick; kicking a running one from the GIC
       update path is unsafe (the update runs on vCPU/main-loop threads). */
    if (cs && cs->halted) qemu_cpu_kick(cs);
}

uint64_t henge_vcpu_runs[8];
int henge_auth_started[8];

static int henge_irq_line_get(void *ctx, unsigned cpu_index, int fiq)
{
    CPUState *cs;

    (void)ctx;
    if (henge_auth_active()) {
        return henge_auth_line((int)cpu_index, fiq);
    }
    if (cpu_index >= HENGE_SEAM_MAX_VCPUS) {
        return 0;
    }
    cs = qatomic_read(&henge_seam_cs[cpu_index]);
    if (!cs) {
        /* No QEMU CPU behind this index: nothing can be asserting. */
        return 0;
    }
    /*
     * B1 (2026-11-19): read the physical level, not the latch.
     *
     * cs->interrupt_request is a latch.  Under TCG it is cleared by
     * arm_cpu_exec_interrupt() when the interrupt is delivered; under henge
     * delivery happens inside the engine, so nothing clears it and it stays
     * high until the guest EOI's and the GIC drops the line.  With smp=2 the
     * IPI path (one vCPU sends an SGI to the other) leaves it stuck, the
     * target vCPU never parks, and the guest spins -- measured as q-fix3
     * (pre-read-through) booting while q-rt/q-henge stall right after the
     * EFI stub.
     *
     * env.irq_line_state is what arm_cpu_set_irq() actually drives: it is set
     * when the GIC raises the line and cleared in the same call that drops
     * it.  That is the single-owner level the seam was meant to read.
     */
    /* B4: the 10:04 build read the latch; keep it so the stall reproduces.
       The assert below is the §1 per-CPU audit: if this ever fires, the hook
       is reading somebody else's CPUState and branch B is the answer. */
    {
        static int checked[HENGE_SEAM_MAX_VCPUS];
        CPUState *own = qemu_get_cpu(cpu_index);
        if (cpu_index < HENGE_SEAM_MAX_VCPUS && !checked[cpu_index] && own != cs) {
            checked[cpu_index] = 1;
            warn_report("henge: seam cpu%u maps to %p, qemu_get_cpu() says %p",
                        cpu_index, (void *)cs, (void *)own);
        }
    }
    {
        /* 退出层探针（HENGE_EXIT_DUMP=1）：引擎每个块边界都会经过这里，
           即使 vCPU 从不回宿主也能读到停顿时的权威线 + GIC 内部判定状态。
           诊断读数：与主循环的 timer 写存在并发读，仅用于定位。 */
        static int64_t last_dump[HENGE_SEAM_MAX_VCPUS];
        static int on = -1;
        if (on < 0) on = getenv("HENGE_EXIT_DUMP") != NULL;
        if (on && cpu_index < HENGE_SEAM_MAX_VCPUS && !fiq) {
            int64_t now = g_get_monotonic_time();
            if (now - last_dump[cpu_index] >= 100000) {
                uint32_t pstate = ARM_CPU(cs)->env.uncached_cpsr;
                last_dump[cpu_index] = now;
                fprintf(stderr, "henge-exitdump: cpu%u t=%lldus line=%x I=%u F=%u pc=%llx\n",
                        cpu_index, (long long)now,
                        ARM_CPU(cs)->env.irq_line_state,
                        (pstate >> 7) & 1, (pstate >> 6) & 1,
                        (unsigned long long)ARM_CPU(cs)->env.pc);
                henge_gicv2_dump_state(cpu_index);
            }
        }
    }
    return !!(qatomic_read(&ARM_CPU(cs)->env.irq_line_state)
              & (fiq ? CPU_INTERRUPT_FIQ : CPU_INTERRUPT_HARD));
}

static HvCpu *henge_cpu_of(CPUState *cs)
{
    return (HvCpu *)cs->opaque;
}

/*
 * B3 (2026-11-19): the pre-read-through model, restored.
 *
 * The engine now reads HvPerCpu.irq_line (its own copy) again, so somebody has
 * to republish the level wherever the engine could look: before every
 * re-entry, on a kick, and after an MMIO callback.  That is what the five
 * sync points did.  The read-through rewrite is parked until the stuck-line
 * bug behind it is understood: with the honest level the guest livelocked at
 * WFI (daif=0xc0, irq=1, same pc ~7k times/s), and neither reading the level
 * nor refusing to fast-return on a masked interrupt fixed it.
 */
void arm_set_irq_line_hook(void (*fn)(CPUState *cs, int irq, int level));

/* O1 的消费者标记：owner 侧每次线变化都到这里，置 sticky（CPU_EXIT_REQ），
   由链节 thunk 现有的轮询看见。不做任何状态决策。 */
static void henge_irq_line_note(CPUState *cs, int irq, int level)
{
    HvCpu *cpu;
    if (!cs || !(cpu = henge_cpu_of(cs))) {
        return;
    }
    hv_engine_note_irq(cpu, irq, level);
    if (irq == 0 && henge_gic_instr_active()) {
        /* 线边沿只是观测点，不是 settle 点：这里不 dump（dump 在 seam exit 完成处）。 */
        henge_shadow_diff(cs->cpu_index, level ? 1 : 0);
    }
    if (level && cs->cpu_index < 8) {
        henge_ev_ts[cs->cpu_index] = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
}

static void henge_irq_push(CPUState *cs, int site)
{
    HvCpu *cpu;
    uint32_t line;

    if (!cs || !(cpu = henge_cpu_of(cs))) {
        return;
    }
    /*
     * Authority mode: the only writer of the line is the engine's own GIC.
     *
     * env.irq_line_state belongs to QEMU's (now dead) GIC and reads 0 forever,
     * so copying it here did not "push" anything -- it *cleared* a line the
     * engine had just raised.  Measured on authority smp1: the kicker saw the
     * vtimer line rise (auth-kline v=1), called cpu_interrupt() under the BQL,
     * that kick reached henge_kick_vcpu_thread() -> this copy, and the line was
     * 0 again before the vCPU ran (auth-kline v=0) -- the boot CPU then parked
     * in cpu_do_idle with PPI 27 level=1, enabled, and line=0, forever.
     *
     * Same disease as hv_engine_note_irq()'s early return in round 138.
     */
    if (henge_auth_active()) {
        return;
    }
    line = ARM_CPU(cs)->env.irq_line_state;
    {
        int before = hv_engine_get_irq(cpu, 0);
        hv_engine_set_irq(cpu, !!(line & CPU_INTERRUPT_HARD),
                          !!(line & CPU_INTERRUPT_FIQ));
        if (getenv("HV_PUSH_STATS")) {
            int after = hv_engine_get_irq(cpu, 0);
            if (before != after || line)
                fprintf(stderr, "henge-copy: t=%lldus site=%d cpu%u line=%x copy %d->%d\n",
                        (long long)g_get_monotonic_time(), site, cs->cpu_index, line,
                        before, after);
        }
    }
    /* Push observability: which site still runs in the GICv2 spin, with what line
       and when.  A frozen copy with an old timestamp is the stale-line signature. */
    {
        static int ps_on = -1;
        static unsigned ps_n;
        if (ps_on < 0) ps_on = getenv("HV_PUSH_STATS") != NULL;
        if (ps_on) {
            ps_n++;
            /* 前 8 条 + 所有非零线的 push：零线的 push 只证明"当时没线"，不证明"线从没来"。 */
            if (ps_n <= 8 || line != 0)
                fprintf(stderr, "henge-push: t=%lldus site=%d cpu%u line=%x pc=%llx\n",
                        (long long)g_get_monotonic_time(), site, cs->cpu_index,
                        line, (unsigned long long)ARM_CPU(cs)->env.pc);
        }
    }
}

/* henge-cpu.c: answer an exit that is really "QEMU owns this register/call".
 * Returns true if it was serviced and the engine should simply be re-entered. */
bool henge_service_external_exit(CPUState *cs, HvCpu *cpu, int r);

/* henge-accel.c: the engine's clock, and its two interrupt input lines. */
void henge_timer_setup(HvMachine *m, uint64_t freq);
void henge_timer_calibrate(HvMachine *m);

/*
 * There is deliberately no "push the line into the engine" function here any
 * more.  It had five call sites and each was a snapshot that could go stale
 * before the engine looked.  The engine now asks QEMU directly (irq_line_get,
 * installed by henge_engine_register_cpu), which is MTTCG's own read-through
 * model: one owner, one reader, no copy in between.
 */

/*
 * Turn an engine exit into whatever QEMU expects the vCPU thread to do next.
 *
 * Read this together with the exit enum: the engine only comes back out of
 * hv_run() for things it cannot handle itself, because branches, exceptions,
 * system registers and self-modifying code are all dealt with inside the run
 * loop.  That is why there is no HV_EXIT_MMIO here -- device accesses are
 * serviced inline through henge_mmio_forward() and never unwind the loop.
 */
static void henge_dispatch_exit(CPUState *cs, int r)
{
    switch (r) {
    case HENGE_EXIT_HALT:
        /*
         * PSCI CPU_OFF, or the guest asked to stop: idle until something
         * wakes us (an interrupt, or the monitor).
         *
         * With PSCI in the engine, SYSTEM_OFF and SYSTEM_RESET are only
         * *state* there: the engine sets cpu->halted to 1 or 2 for every CPU
         * and kicks them, exactly like KVM's kvm_psci_call() sets
         * KVM_SYSTEM_EVENT_SHUTDOWN/RESET for userspace to act on.  The host
         * half is these two lines.  Both requests are safe off the BQL (they
         * set a flag and wake the main loop), and this thread does not hold it
         * here.
         */
        {
            int why = hv_engine_cpu_halted(cs->opaque);
            if (why == 1) {
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
            } else if (why == 2) {
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            }
        }
        cs->halted = 1;
        break;

    case HENGE_EXIT_WFI:
        /*
         * WFI/WFE, and every sleep in the engine now ends here (see
         * HV_WFI_HOST in engine/core/dispatch.c).
         *
         * Setting halted is what makes the host park; leaving it set is enough,
         * because arm_cpu_has_work() is consulted right after and returns true
         * whenever a real interrupt is pending -- so a guest whose line is up
         * but whose PSTATE.I masks it is not parked, it simply runs again and
         * unmasks.  No manual CPU_INTERRUPT_HARD clearing belongs here: with
         * the line now copied from env.irq_line_state the level is truthful,
         * and clearing it would only drop a genuine interrupt.
         */
        cs->halted = 1;
        break;

    case HENGE_EXIT_NONE:
    case HENGE_EXIT_BRANCH:
    case HENGE_EXIT_SYSREG:
    case HENGE_EXIT_EXCEPTION:
    case HENGE_EXIT_FLUSH:
        /* Internal states that should have been consumed by the dispatcher
         * before returning.  Looping again is the safe response. */
        break;

    case HENGE_EXIT_UNDEF:
    case HENGE_EXIT_UNSUPPORTED:
    case HENGE_EXIT_FAULT_LOOP:
    default:
        /*
         * Not recoverable by going around again: the translator cannot encode
         * this instruction (or the guest is dead).  Spinning here would turn a
         * clear failure into a hang, which is the one outcome that costs a day
         * to diagnose.  Stop the whole VM and say where.
         */
        error_report("henge: vCPU %d stopped at pc=0x%016" PRIx64
                     ", exit reason %d (%s)", cs->cpu_index,
                     (uint64_t)ARM_CPU(cs)->env.pc, r,
                     r == HENGE_EXIT_UNDEF ? "undefined instruction" :
                     r == HENGE_EXIT_UNSUPPORTED ? "untranslatable instruction" :
                     r == HENGE_EXIT_FAULT_LOOP ? "exception vector faulted" :
                     "unknown");
        vm_stop(RUN_STATE_INTERNAL_ERROR);
        cs->halted = 1;
        break;
    }
}

/* 原引擎的 1–2.5 ms kicker（WindowsiOS/WindowsPixel host 里的 kicker_thread）：
   不管客机在跑什么，每 2.5 ms 把每个 vCPU 踢回 dispatcher 一次，服务设备、重装定时器、
   检查中断。移植时漏掉了这根节拍器（FINDINGS 里的 "missing 1 ms kicker"）。
   HENGE_KICK_US 可调（0 = 关）。 */
static void *henge_kicker_thread(void *arg)
{
    HvMachine *m = arg;
    static int us = -1;
    if (us < 0) {
        const char *e = getenv("HENGE_KICK_US");
        us = e ? atoi(e) : 2500;
    }
    while (us > 0) {
        usleep(us);
        hv_machine_kick_all(m);
        /*
         * HENGE_HEART=1: what each vCPU is doing, from a thread that is not
         * either vCPU.  The A2 stalls (a secondary in idle forever, the boot
         * CPU inside one call) need three numbers together: the engine's pc
         * (where), daif (masked or not) and the run counter (progressing or
         * not).  Printed from the kicker because a stalled vCPU cannot print.
         */
        if (getenv("HENGE_IAR_LAT")) {
            static uint64_t ticks;
            if ((++ticks % 2000) == 0)   /* ~5 s at the default 2.5 ms period */
                hv_gicv3_iar_lat_dump();
        }
        if (getenv("HENGE_HEART")) {
            static uint64_t beats;
            if (++beats % 200 == 0) {
                for (int ci = 0; ci < 8; ci++) {
                    CPUState *k = qemu_get_cpu(ci);
                    HvCpu *hc = k ? henge_cpu_of(k) : NULL;
                    uint64_t pc = 0, daif = 0, el = 0;
                    if (!hc) {
                        continue;
                    }
                    hv_engine_get_cpu_state(hc, &pc, &daif, &el);
                    fprintf(stderr, "henge-heart: cpu%d pc=%llx daif=%llx el=%llu "
                            "halted=%d off=%d runs=%llu line=%d ireq=%x lstate=%x\n",
                            ci, (unsigned long long)pc, (unsigned long long)daif,
                            (unsigned long long)el, (int)k->halted,
                            hv_engine_cpu_off(hc),
                            (unsigned long long)henge_vcpu_runs[ci],
                            henge_auth_active() ? henge_auth_line(ci, 0) : -1,
                            (unsigned)k->interrupt_request,
                            (unsigned)ARM_CPU(k)->env.irq_line_state);
                    /*
                     * HENGE_HEART_STACK=1: walk the guest's own stack out of
                     * RAM.  A spin inside one block (a poll loop, a udelay)
                     * leaves the caller's return addresses there, and that is
                     * the only way to name it: the engine's pc names the loop,
                     * not who asked for the wait.
                     *
                     * Kernel linear map: VA = PA + 0xffff800040000000 on this
                     * guest (RAM at 0x40000000, kernel at 0xffff800080000000).
                     */
                    if (getenv("HENGE_HEART_STACK") && pc >= 0xffff800080000000ull &&
                        pc < 0xffff800081800000ull) {
                        uint64_t sp = hv_engine_cpu_sp(hc);
                        if (sp >= 0xffff800040000000ull) {
                            uint64_t w[32];
                            memset(w, 0, sizeof w);
                            if (!bql_locked()) {
                                bql_lock();
                            }
                            address_space_rw(&address_space_memory,
                                             sp - 0xffff800040000000ull,
                                             MEMTXATTRS_UNSPECIFIED, w, sizeof w,
                                             false);
                            bql_unlock();
                            for (int i = 0; i < 32; i++) {
                                if (w[i] >= 0xffff800080000000ull &&
                                    w[i] < 0xffff800081800000ull) {
                                    fprintf(stderr, "henge-heart-stack: cpu%d "
                                            "sp=%llx [%d]=%llx\n", ci,
                                            (unsigned long long)sp, i,
                                            (unsigned long long)w[i]);
                                }
                            }
                        }
                    }
                }
            }
        }
        /*
         * PSCI CPU_ON bridge (KVM's kvm_vcpu_kick).
         *
         * The engine's conduit resets the target HvCpu and wakes it on its own
         * wake_cv, but the target's *QEMU* thread is parked on halt_cond and
         * only a kick plus halted=0 gets it back into hv_run.  Poll here rather
         * than reaching into the engine from the GIC path: the engine is the
         * writer of "this CPU is on now", the host only follows it.
         *
         * Once per CPU start, and only for a CPU that is not off -- a CPU_OFF
         * target must stay parked.
         *
         * The gate is the engine's `off` bit, NOT cs->halted.  Requiring
         * halted here looked harmless and was a flaky SMP bring-up: whether the
         * secondary's thread happened to have parked before the poll decided
         * whether this bridge ever ran.  When it had not (the thread was still
         * spinning in the "not started yet" gate with halted already 0), nobody
         * set started and nobody kicked, so the guest's CPU1 timed out with
         * "failed to come online" while PSCI had returned success.  Kicking a
         * CPU that is already awake is a no-op, so the state check is the only
         * one this needs.
         */
        for (int ci = 1; ci < 8; ci++) {
            extern int henge_auth_started[8];
            CPUState *k = qemu_get_cpu(ci);
            HvCpu *hc;
            if (!k || __atomic_load_n(&henge_auth_started[ci], __ATOMIC_ACQUIRE)) {
                continue;
            }
            hc = henge_cpu_of(k);
            if (!hc || hv_engine_cpu_off(hc)) {
                continue;
            }
            __atomic_store_n(&henge_auth_started[ci], 1, __ATOMIC_RELEASE);
            {
                extern uint64_t henge_psci_on_count;
                __atomic_add_fetch(&henge_psci_on_count, 1, __ATOMIC_RELAXED);
            }
            if (!bql_locked()) {
                bql_lock();
                k->halted = 0;
                /*
                 * QEMU's own scheduling predicates read ARMCPU.power_state:
                 * arm_cpu_has_work() answers false for a CPU it believes is
                 * PSCI_OFF, so the parked thread ignored every interrupt we
                 * kicked it with.  The secondary then sat in WFI forever while
                 * the boot CPU hung in stop_machine -- RCU's expedited grace
                 * period sends an IPI and polls in __delay (the symbol name was
                 * misleading; the loop calls arch_timer_read_counter).
                 *
                 * KVM's kvm_vcpu_reset() sets the vcpu state to RUNNABLE in the
                 * same place; this is that half of CPU_ON, host side.  The
                 * engine owns the architectural state, this only makes QEMU
                 * willing to schedule it again.
                 */
                ARM_CPU(k)->power_state = PSCI_ON;
                ARM_CPU(k)->env.halt_reason = NOT_HALTED;
                /*
                 * The kick must happen with the BQL held, because the target
                 * waits on halt_cond with the BQL as its mutex: a broadcast
                 * issued outside the mutex can land between the waiter's
                 * cpu_thread_is_idle() check and its qemu_cond_wait(), and is
                 * then lost -- the secondary never runs, PSCI had returned
                 * success, and the guest reports "CPU1: failed to come online"
                 * after six seconds.  Measured before this: 2 of 6 runs.
                 * generic_handle_interrupt() kicks under the same BQL for the
                 * same reason.
                 */
                qemu_cpu_kick(k);
                bql_unlock();
            } else {
                k->halted = 0;
                ARM_CPU(k)->power_state = PSCI_ON;
                ARM_CPU(k)->env.halt_reason = NOT_HALTED;
                qemu_cpu_kick(k);
            }
        }
        /* 翻权威期：引擎 GIC 置线只置标志，QEMU 侧的 kick 在 kicker 线程执行
           （GIC update 跑在 vCPU/主循环线程，直接 qemu_cpu_kick 会崩）。 */
        if (henge_auth_active()) {
            if (getenv("HENGE_AUTH_TRACE")) {
                static int once;
                static uint64_t loops;
                if (!once) {
                    once = 1;
                    fprintf(stderr, "auth-kinit: accel_m=%p\n", (void *)henge_accel_machine());
                }
                if ((++loops % 400) == 0)
                    fprintf(stderr, "auth-kalive: loops=%llu\n", (unsigned long long)loops);
            }
            for (int ci = 0; ci < 8; ci++) {
                {
                    static int last[8];
                    CPUState *k = qemu_get_cpu(ci);
                    int cur = k ? henge_auth_line(ci, 0) : 0;
                    if (getenv("HENGE_AUTH_TRACE") && cur != last[ci])
                        fprintf(stderr, "auth-kline: ci=%d v=%d halted=%d\n",
                                ci, cur, k ? (int)k->halted : -1);
                    /* 线上升的瞬间在 BQL 下置 QEMU 旗（镜像 arm_cpu_set_irq）：
                       置旗与 broadcast 必须和 park 的 check+wait 同锁，否则丢唤醒。
                       只在 0→1 过渡时付 BQL（timer ≈1.26k/s），不是每 2.5ms tick。 */
                    if (cur && !last[ci] && k && k->halted) {
                        if (!bql_locked()) {
                            if (getenv("HENGE_AUTH_TRACE"))
                                fprintf(stderr, "auth-bql: lock ci=%d\n", ci);
                            bql_lock();
                            if (getenv("HENGE_AUTH_TRACE"))
                                fprintf(stderr, "auth-bql: got ci=%d\n", ci);
                            cpu_interrupt(k, CPU_INTERRUPT_HARD);
                            bql_unlock();
                        } else {
                            cpu_interrupt(k, CPU_INTERRUPT_HARD);
                        }
                    }
                    last[ci] = cur;
                    /*
                     * Same mutex rule as the CPU_ON bridge: a broadcast issued
                     * without the BQL can land between the waiter's idle check
                     * and its qemu_cond_wait() and be lost.  Take the BQL for
                     * this one kick; it only runs for a halted CPU with the
                     * line up, which is exactly the case that must not be lost.
                     */
                    if (k && k->halted && cur) {
                        if (!bql_locked()) {
                            bql_lock();
                            qemu_cpu_kick(k);
                            bql_unlock();
                        } else {
                            qemu_cpu_kick(k);
                        }
                    }
                }
            }
            if (getenv("HENGE_AUTH_TRACE")) {
                static uint64_t ns;
                if (++ns % 20 == 0) {
                    for (int ci = 0; ci < 2; ci++) {
                        CPUState *k = qemu_get_cpu(ci);
                        HvCpu *hc = k ? henge_cpu_of(k) : NULL;
                        uint64_t pc = 0, daif = 0, el = 0;
                        if (hc) {
                            hv_engine_get_cpu_state(hc, &pc, &daif, &el);
                            uint64_t wk = 0, ig = 0, ct = 0;
                            int g27 = 0, p27 = 0, hp = -2, pend27 = 0, is27 = 0, ig127 = 0;
                            uint64_t pmr27 = 0, ig0 = 0, ev = 0;
                            henge_auth_gic_state(ci, &wk, &ig, &ct);
                            henge_auth_probe_inputs(ci, 27, &pend27, &is27, &g27, (int *)&ig0, &ig127, &p27, &pmr27, &hp, &ev);
                            fprintf(stderr, "auth-funnel: on=%llu sgi_sent=%llu sgi_acc=%llu/%llu ppi_taken=%llu/%llu runs=%llu/%llu\n",
                                    (unsigned long long)henge_psci_on_count,
                                    (unsigned long long)hv_gicv3_sgi_sent,
                                    (unsigned long long)hv_gicv3_sgi_accept[0],
                                    (unsigned long long)hv_gicv3_sgi_accept[1],
                                    (unsigned long long)hv_gicv3_ppi_taken[0],
                                    (unsigned long long)hv_gicv3_ppi_taken[1],
                                    (unsigned long long)henge_vcpu_runs[0],
                                    (unsigned long long)henge_vcpu_runs[1]);
                            {
                                uint64_t sc = 0, tb = 0, tc = 0, ma = 0;
                                HvCpu *hc1 = NULL;
                                CPUState *k1 = qemu_get_cpu(1);
                                if (k1) hc1 = henge_cpu_of(k1);
                                if (hc1) {
                                    hv_engine_mmu_state(hc1, &sc, &tb, &tc, &ma);
                                    fprintf(stderr, "auth-mmu1: sctlr=%llx ttbr0=%llx tcr=%llx mair=%llx\n",
                                            (unsigned long long)sc, (unsigned long long)tb,
                                            (unsigned long long)tc, (unsigned long long)ma);
                                }
                            }
                            fprintf(stderr, "auth-irq: rise=%llu/%llu inj=%llu/%llu masked=%llu/%llu taken=%llu/%llu\n",
                                    (unsigned long long)hv_line_rises[0],
                                    (unsigned long long)hv_line_rises[1],
                                    (unsigned long long)hv_irq_injected[0],
                                    (unsigned long long)hv_irq_injected[1],
                                    (unsigned long long)hv_irq_masked[0],
                                    (unsigned long long)hv_irq_masked[1]) , fprintf(stderr, "auth-taken: %llu/%llu\n",
                                    (unsigned long long)hv_irq_taken[0],
                                    (unsigned long long)hv_irq_taken[1]);
                            fprintf(stderr, "auth-wake: n0=%llu n1=%llu\n",
                                    (unsigned long long)henge_auth_wake_n[0],
                                    (unsigned long long)henge_auth_wake_n[1]);
                            fprintf(stderr, "auth-heart: cpu%d pc=%llx daif=%llx el=%llu halted=%d "
                                    "gic: waker=%llx igrpen1=%llu ctlr=%llx line=%d ppi27(lvl/lat/en)=%d/%d/%d "
                                    "vt(ctl=%llu cval=%llx) hppi-inputs: pend=%d is=%d grp=%d ig0=%d ig1=%d prio=%d pmr=%llu hppi=%d evals=%llu\n",
                                    ci, (unsigned long long)pc, (unsigned long long)daif,
                                    (unsigned long long)el, (int)(k ? k->halted : -1),
                                    (unsigned long long)wk, (unsigned long long)ig,
                                    (unsigned long long)ct, henge_auth_line(ci, 0),
                                    ({int l=0,t=0,e=0; henge_auth_ppi_state(ci,27,&l,&t,&e); l;}),
                                    ({int l=0,t=0,e=0; henge_auth_ppi_state(ci,27,&l,&t,&e); t;}),
                                    ({int l=0,t=0,e=0; henge_auth_ppi_state(ci,27,&l,&t,&e); e;}),
                                    (unsigned long long)(k ? (ARM_CPU(k)->env.cp15.c14_timer[GTIMER_VIRT].ctl & 7) : 0),
                                    (unsigned long long)(k ? ARM_CPU(k)->env.cp15.c14_timer[GTIMER_VIRT].cval : 0));
                        }
                    }
                }
            }
        }
    }
    return NULL;
}

static void *henge_cpu_thread_fn(void *arg)
{
    CPUState *cs = arg;
    HvCpu *cpu;
    /*
     * Per-vCPU exit tally, for one question only: is this vCPU looping
     * without making progress?
     *
     * The shape of the nohz failure -- an *idle* CPU taking more interrupts
     * than the busy one, then an RCU stall 30 s later -- has two candidate
     * mechanisms that look identical from the guest side, and the difference
     * decides where the fix goes:
     *
     *   a) the guest really is idle and the tick is still firing at HZ (the
     *      engine hands back a phantom level because a level copied at three
     *      sync points cannot track QEMU's edge-latched CPU_INTERRUPT_HARD);
     *   b) the vCPU never parks at all.  qemu_process_cpu_events() blocks on
     *      cpu_thread_is_idle(), which returns false while
     *      arm_cpu_has_work(cs) is true -- and that is true exactly while
     *      CPU_INTERRUPT_HARD is set.  henge never calls cpu_reset_interrupt(),
     *      so if the flag ever outlives the interrupt inside the engine, this
     *      thread spins: hv_run -> WFI -> halted=1 -> not idle -> hv_run...
     *
     * In (a) hv_run returns HENGE_EXIT_WFI a few hundred times a second.  In
     * (b) it returns thousands to millions of times a second, in an unbroken
     * streak, because nothing between the returns ever blocks.  So the
     * discriminator is the longest unbroken WFI streak, not the rate.
     *
     * Kept as `static` per-CPU counters rather than a struct member: HvCpu is
     * private to the engine and this TU may not see it.
     */
    static struct {
        uint64_t runs, wfi, halt, other;
        uint64_t streak, max_streak;
        int64_t  last_wfi_ns;
    } ex[HV_MAX_CPUS_SHIM];
    unsigned cix = cs->cpu_index < HV_MAX_CPUS_SHIM ? cs->cpu_index : 0;

    rcu_register_thread();

    {
        static int kicker_started;
        static QemuThread kicker;
        if (qatomic_cmpxchg(&kicker_started, 0, 1) == 0) {
            qemu_thread_create(&kicker, "henge-kick", henge_kicker_thread,
                               henge_accel_machine(), QEMU_THREAD_DETACHED);
                    henge_shadow_init(henge_accel_machine());
        }
    }

    bql_lock();
    qemu_thread_get_self(cs->thread);
    cs->thread_id = qemu_get_thread_id();
    current_cpu = cs;

    /*
     * Bridge, step 1 of 2: QEMU has already built the CPUARMState (arm_load_kernel
     * ran cpu_set_pc() on it after arm_cpu_reset_hold() zeroed env->pc), so the
     * entry point lives in ARM_CPU(cs)->env, NOT in anything the engine knows.
     * Read it here, on the vCPU thread, before the first hv_run().
     */
    /* 范围牙：v2 配置在创建期响亮拒绝。用机器属性判，不用 gicv3state——后者在
       某些顺序下 vCPU 线程先于 GIC realize，会误拒 v3（its=on 实测）。 */
    {
        static int scope_checked;
        if (!scope_checked) {
            scope_checked = 1;
            char *gv = object_property_get_str(qdev_get_machine(), "gic-version", NULL);
            if (gv && strcmp(gv, "2") == 0) {
                fprintf(stderr, "henge: GICv2 configuration is OUT OF SCOPE (seam assumes GICv3); "
                        "use -machine virt,gic-version=3. Refusing to start.\n");
                exit(1);
            }
            g_free(gv);
        }
    }
    fprintf(stderr, "henge-vcpu: cpu%d thread start (pc=%llx)\n",
            cs->cpu_index, (unsigned long long)ARM_CPU(cs)->env.pc);
    cpu = henge_cpu_of(cs);
    if (hv_engine_load_state(cpu, &ARM_CPU(cs)->env) != 0) {
        /* The message is already printed; there is no sane way to run the
         * guest with the wrong privilege level. */
        cpu_thread_signal_created(cs);
        cpu_thread_signal_destroyed(cs);
        bql_unlock();
        rcu_unregister_thread();
        return NULL;
    }

    /*
     * CNTFRQ comes from the CPU object QEMU built, not from any constant in
     * this accelerator: it is the frequency the host's gtimer divides its
     * virtual clock by, so it is also the frequency the guest's deadlines are
     * expressed in.  Read it once, after the CPU is realized.
     */
    henge_timer_setup(henge_accel_machine(), ARM_CPU(cs)->gt_cntfrq_hz);

    cpu_thread_signal_created(cs);
    qemu_guest_random_seed_thread_part2(cs->random_seed);

    /*
     * The parking of a halted vCPU happens in qemu_process_cpu_events(), not
     * here, and that is worth stating because it is not obvious from reading
     * this loop: cpu_can_run() only looks at ->stop and ->stopped, never at
     * ->halted.  What keeps a -smp 4 guest's three idle secondaries out of
     * hv_run() is cpu_thread_is_idle() (system/cpus.c), which returns false
     * when ->halted is clear and otherwise calls our
     * henge_vcpu_thread_is_idle(); the thread then blocks on cpu->halt_cond
     * with the BQL released.  It is woken by kick_vcpu_thread -> hv_cpu_wake.
     * If henge_vcpu_thread_is_idle() ever reported "not idle" for a halted
     * CPU, four threads would enter the engine with a stale PC.
     */
    do {
        /*
         * No env re-sync here, deliberately.  There is no hook that fires after
         * QEMU rewrites a parked vCPU's env: cpu_synchronize_post_reset() is
         * called explicitly and only by s390x, so ARM's reset path never
         * reaches an accelerator through it (checked: the only callers are
         * target/s390x/sigp.c and the nvmm ops table).  The one place that does
         * rewrite env for a parked CPU -- PSCI CPU_ON -- is handled where it
         * happens instead; see henge_service_psci().
         */
        int64_t t_park0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        int was_halted = cs->halted;
        /*
         * 宿主侧 halt-polling（KVM halt_poll_ns 的同构）：决定睡之前先有界轮询一小段，
         * 短等（UEFI 里大量 ms 级 park）不付 futex + main-loop 调度往返；
         * 长睡仍然真睡。poll 期间不持 BQL，只看 QEMU 自己的 idle 谓词。
         */
        int64_t ev_before = henge_ev_ts[cix];
        if (was_halted) {
            /* 第四戳：park 入口的 armed-deadline Δ（virtual 域，1:1 wall）。 */
            static int64_t poll_ns = -1;
            if (poll_ns < 0) {
                const char *e = getenv("HENGE_HALT_POLL_NS");
                poll_ns = e ? strtoll(e, NULL, 0) : 100000;  /* 默认 100 us */
            }
            if (poll_ns > 0) {
                int64_t dl = t_park0 + poll_ns;
                while (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) < dl) {
                    if (!cpu_thread_is_idle(cs)) {
                        break;
                    }
                    __asm__ volatile("yield" ::: "memory");
                }
            }
        }
        if (was_halted && henge_auth_active()) {
            /* QEMU 的 GIC 已退役，它留下的 CPU_INTERRUPT_HARD 是陈旧旗标；
               在 park 前按引擎线清理，保证 cpu_has_work 与权威 GIC 一致。 */
            int ci = (int)cs->cpu_index;
            if (!henge_auth_line(ci, 0)) {
                /* 该点可能已持 BQL（seam 服务段），bql_locked() 是每线程判定。 */
                if (!bql_locked()) {
                    bql_lock();
                    cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
                    bql_unlock();
                } else {
                    cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
                }
            }
        }
        qemu_process_cpu_events(cs);
        {
            extern int henge_auth_started[8];
            if (henge_auth_active() && (int)cs->cpu_index > 0 &&
                !__atomic_load_n(&henge_auth_started[(int)cs->cpu_index],
                                 __ATOMIC_ACQUIRE))
                continue;   /* 次核在 PSCI CPU_ON（kicker 桥置 started）前不得进引擎 */
        }
        if (was_halted && henge_auth_active() && cs->halted) {
            int ci0 = (int)cs->cpu_index;
            if (!henge_auth_line(ci0, 0))
                hv_cpu_wait(cpu, 2000000);   /* 引擎自己的 wake_cv：2ms 超时兜底 */
        }
        if (was_halted && cpu_can_run(cs)) {
            /* 唤醒原因 + wake_late：事件置位 → running。 */
            static struct { uint64_t n, ev, to, none, wl_sum[2], wl_hist[2][3]; } wk[HV_MAX_CPUS_SHIM];
            int64_t last_ev_val = henge_ev_ts[cix];
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            ARMCPU *acpu = ARM_CPU(cs);
            ARMCPU *a2 = acpu;
            (void)a2;
            int64_t now_virt = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            int64_t cval = a2->env.cp15.c14_timer[GTIMER_VIRT].cval;
            int armed = (int)(a2->env.cp15.c14_timer[GTIMER_VIRT].ctl & 1) && a2->env.cp15.c14_timer[GTIMER_VIRT].cval >= 0;
            int evt = last_ev_val > ev_before;   /* 事件在 park 期间置位 */
            int reason = evt ? 0 : (armed && now_virt >= cval ? 1 : 2);
            wk[cix].n++;
            if (reason == 0) { wk[cix].ev++; uint64_t d = (uint64_t)(now - last_ev_val);
                wk[cix].wl_sum[0] += d; wk[cix].wl_hist[0][d < 500000 ? 0 : d < 2000000 ? 1 : 2]++; }
            else if (reason == 1) wk[cix].to++;
            else wk[cix].none++;
            if (getenv("HENGE_WAKE_STATS") && (wk[cix].n % 256) == 0)
                fprintf(stderr, "henge-wake: cpu%u n=%llu ev=%llu timeout=%llu none=%llu "
                        "wl_avg=%lluus hist(<0.5/<2/>=2ms)=%llu/%llu/%llu\n", cix,
                        (unsigned long long)wk[cix].n, (unsigned long long)wk[cix].ev,
                        (unsigned long long)wk[cix].to, (unsigned long long)wk[cix].none,
                        (unsigned long long)(wk[cix].ev ? wk[cix].wl_sum[0] / wk[cix].ev / 1000 : 0),
                        (unsigned long long)wk[cix].wl_hist[0][0], (unsigned long long)wk[cix].wl_hist[0][1],
                        (unsigned long long)wk[cix].wl_hist[0][2]);
        }
        if (was_halted && cpu_can_run(cs)) {
            /*
             * No hv_engine_load_state() here.  It used to run in authority
             * mode "because PSCI/QEMU rewrote the parked vCPU's env".
             *
             * That reasoning was the identity disease: CPUARMState is not a
             * writer of guest state, it is a *snapshot* of the engine taken by
             * hv_engine_save_state() at a seam.  env->pc is written there and
             * the old QEMU-side PSCI seam advanced only the engine's pc,
             * so reloading on wake put the vCPU back on the HVC it had already
             * completed, with that call's stale
             * x0..x3 (the return value -1 and its argument 0xc4000012) and the
             * stale sp of that call (0x...c90, which is where the "+0x10 SP"
             * of rounds 131-138 came from: the whole vCPU state, not a stack
             * offset).  The guest re-entered __arm_smccc_hvc at
             * 0xffff8000800244ec and faulted on `stp x0,x1,[x4]` -- a data
             * abort against a stack slot that had been reused since.
             *
             * The only writer of env while a vCPU is parked is QEMU-owned
             * PSCI: CPU_ON's arm_handle_psci_call() resets the target and
             * writes its entry PC, and that target then needs the reload.  So
             * the reload belongs to that mode alone, not to the wake path.
             *
             * KVM has one owner of a vCPU's state (the vcpu fd) and nothing
             * reinstalls it on wake; this is the same rule.
             */
            /* 唤醒税：halt_cond 上的实际等待时长（C2 的账单）。 */
            static struct { uint64_t n, sum_ns, max_ns, hist[5]; } pk[HV_MAX_CPUS_SHIM];
            int64_t d = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t_park0;
            pk[cix].n++;
            pk[cix].sum_ns += (uint64_t)d;
            if ((uint64_t)d > pk[cix].max_ns) pk[cix].max_ns = (uint64_t)d;
            pk[cix].hist[d < 50000 ? 0 : d < 500000 ? 1 : d < 2000000 ? 2 :
                         d < 5000000 ? 3 : 4]++;
            if (getenv("HENGE_PARK_STATS") && (pk[cix].n % 256) == 0) {
                fprintf(stderr, "henge-park: cpu%u n=%llu sum=%llums avg=%lluus max=%lluus "
                        "hist(<50us/<0.5/<2/<5/>=5ms)=%llu/%llu/%llu/%llu/%llu\n", cix,
                        (unsigned long long)pk[cix].n,
                        (unsigned long long)(pk[cix].sum_ns / 1000000),
                        (unsigned long long)(pk[cix].sum_ns / pk[cix].n / 1000),
                        (unsigned long long)(pk[cix].max_ns / 1000),
                        (unsigned long long)pk[cix].hist[0], (unsigned long long)pk[cix].hist[1],
                        (unsigned long long)pk[cix].hist[2], (unsigned long long)pk[cix].hist[3],
                        (unsigned long long)pk[cix].hist[4]);
            }
        }

        if (cpu_can_run(cs)) {
            int r;

            cs->halted = 0;
            /*
             * The counterpart to henge_kick_vcpu_thread()'s request_stop():
             * a stop the host pulled left the engine's halted set, and
             * run_loop() returns HV_EXIT_HALT immediately while it is.  Clearing
             * it here -- only on the path that has already decided this vCPU may
             * run -- keeps a resumed vCPU from spinning on HALT without ever
             * executing an instruction.
             */
            hv_engine_cpu_clear_stop(cpu);

            /*
             * No line copy here any more.  The engine reads the level from
             * this side (henge_engine_register_cpu -> irq_line_get), so the
             * first block after re-entry asks QEMU directly and cannot miss a
             * line raised between the kick and this point.  Copying was the
             * bug: it fixed the level as of *here*, and the level that
             * mattered was the one at the block boundary the engine resumed at.
             */

            /* ---- the MTTCG lock order ---- */
            bql_unlock();
            /*
             * Seam exits (an unmodelled system register, later PSCI) are not
             * reasons to leave the vCPU thread: they are one instruction
             * handed to QEMU.  Service each with the BQL held -- a cpreg's
             * read/writefn can touch device state -- and go straight back into
             * the engine.  The BQL is dropped again for each re-entry so the
             * guest keeps running without it.
             */
            int dump_wanted = 0;
            /* 成本判别：每次 hv_run 之外（宿主往返）的累计时间 + WFI 返回率。
               旧基线用引擎内自旋换延迟（不付宿主往返），新代码真睡，
               必须把 wall-clock 与 CPU/往返账一起读。 */
            static struct { uint64_t wfi, ext, other, outside_ns; int64_t t_exit; uint64_t n; } cost[HV_MAX_CPUS_SHIM];
            for (;;) {
                int64_t t_enter = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                if (cost[cix].t_exit) {
                    cost[cix].outside_ns += (uint64_t)(t_enter - cost[cix].t_exit);
                }
                cost[cix].n++;
                /* C4: site 0 退役 —— 不再在重入前发布快照；权威电平由引擎
                   自己读 hook，变化由 O1/O2 的 sticky 位传递。 */
                r = hv_run(cpu);
                ex[cix].runs++;
                if (cix < 8) __atomic_add_fetch(&henge_vcpu_runs[cix], 1, __ATOMIC_RELAXED);
                if (henge_auth_active() && getenv("HENGE_AUTH_TRACE")) {
                    static int n[HV_MAX_CPUS_SHIM];
                    if (cix < HV_MAX_CPUS_SHIM && n[cix]++ < 20)
                        fprintf(stderr, "auth-exit: cpu%d r=%d pc=%llx line=%d halted=%d\n",
                                (int)cs->cpu_index, r,
                                (unsigned long long)ARM_CPU(cs)->env.pc,
                                henge_auth_line((int)cs->cpu_index, 0), (int)cs->halted);
                }

                if (r == HENGE_EXIT_WFI) {
                    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                    /* 退出层探针：停顿发生后 GIC 内部判定状态的唯一读窗。 */
                    if (getenv("HENGE_EXIT_DUMP")) {
                        static int64_t last_dump[HV_MAX_CPUS_SHIM];
                        int64_t now_us = g_get_monotonic_time();
                        if (cix < HV_MAX_CPUS_SHIM && now_us - last_dump[cix] >= 100000) {
                            last_dump[cix] = now_us;
                            dump_wanted = 1;
                        }
                    }
                    int64_t gap = now_ns - ex[cix].last_wfi_ns;

                    ex[cix].wfi++;
                    ex[cix].last_wfi_ns = now_ns;
                    /*
                     * Count the streak only while the returns are *tight*.
                     * A correctly parked idle vCPU also returns WFI ~250 times
                     * a second, but each return is separated by the time it
                     * actually spent blocked on halt_cond, so the gap is
                     * milliseconds.  A vCPU that never parks returns WFI back
                     * to back and the gap collapses to microseconds.  50 us is
                     * two orders of magnitude away from both.
                     */
                    ex[cix].streak = (gap >= 0 && gap < 50000)
                                     ? ex[cix].streak + 1 : 1;
                    if (ex[cix].streak > ex[cix].max_streak) {
                        ex[cix].max_streak = ex[cix].streak;
                        if (henge_tracing(HENGE_TRACE_IRQ) &&
                            ex[cix].max_streak >= 1000) {
                            fprintf(stderr, "henge: cpu%u tight WFI streak = "
                                    "%" PRIu64 " (gap=%" PRId64 "us, runs=%"
                                    PRIu64 ", hard=%d, halted=%d, req=0x%x)\n",
                                    cix, ex[cix].max_streak, gap / 1000,
                                    ex[cix].runs,
                                    !!(cs->interrupt_request
                                       & CPU_INTERRUPT_HARD),
                                    cs->halted, cs->interrupt_request);
                        }
                    }
                } else {
                    ex[cix].streak = 0;
                    ex[cix].last_wfi_ns = 0;
                    if (r == HENGE_EXIT_HALT) {
                        ex[cix].halt++;
                    } else {
                        ex[cix].other++;
                    }
                }
                if (henge_tracing(HENGE_TRACE_IRQ)) {
                    fprintf(stderr, "henge: hv_run returned %d\n", r);
                }
                cost[cix].t_exit = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                if (r == HENGE_EXIT_WFI) cost[cix].wfi++;
                else if (r == HENGE_EXIT_SYSREG_EXT || r == HENGE_EXIT_PSCI_EXT) cost[cix].ext++;
                else cost[cix].other++;
                if (((cost[cix].n & 0x3ff) == 0) && getenv("HENGE_COST")) {
                    static int64_t last_us[HV_MAX_CPUS_SHIM];
                    int64_t now_us = g_get_monotonic_time();
                    if (now_us - last_us[cix] >= 2000000) {
                        last_us[cix] = now_us;
                        fprintf(stderr, "henge-cost: cpu%u n=%llu wfi=%llu ext=%llu other=%llu "
                                "outside_ms=%llu avg_us=%llu\n", cix,
                                (unsigned long long)cost[cix].n,
                                (unsigned long long)cost[cix].wfi,
                                (unsigned long long)cost[cix].ext,
                                (unsigned long long)cost[cix].other,
                                (unsigned long long)(cost[cix].outside_ns / 1000000),
                                (unsigned long long)(cost[cix].outside_ns / (cost[cix].n ? cost[cix].n : 1) / 1000));
                    }
                }
                if (r != HENGE_EXIT_SYSREG_EXT && r != HENGE_EXIT_PSCI_EXT) {
                    break;
                }
                int64_t t_pre_bql = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                int icls = 7;
                if (r == HENGE_EXIT_SYSREG_EXT) {
                    uint32_t preg = 0;
                    if (hv_engine_sysreg_peek(cpu, &preg)) {
                        unsigned crn = (preg >> 7) & 15, crm = (preg >> 3) & 15, op2 = preg & 7;
                        if (crn == 12 && crm == 12 && op2 == 5) icls = 0;
                        else if (crn == 12 && crm == 12 && op2 == 1) icls = 1;
                        else if (crn == 12 && crm == 12 && op2 == 0) icls = 2;
                        else if (crn == 4 && crm == 6) icls = 3;
                        else if (crn == 12) icls = 4;
                        else if (crn == 14) icls = 5;
                        else icls = 7;
                    }
                }
                bql_lock();
                int64_t t_post_bql = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                henge_service_external_exit(cs, cpu, r);
                int64_t t_post_svc = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                /*
                 * Service stays, copy goes.  An ICC_EOIR1 write here really
                 * does reach QEMU's GIC and really does drop the line; the
                 * engine will read the new level at the next block boundary
                 * on its own, so pushing a snapshot now would only add a
                 * second, staler opinion.
                 */
                bql_unlock();
                {
                    static struct { uint64_t in, bql, svc, out; } seg[HV_MAX_CPUS_SHIM];
                    static struct { uint64_t n, bql, fn; } bycls[8];
                    static uint64_t env_sum[HV_MAX_CPUS_SHIM], res_sum[HV_MAX_CPUS_SHIM], env_n[HV_MAX_CPUS_SHIM];
                    static uint64_t iar_hist[4];
                    seg[cix].in += (uint64_t)(t_pre_bql - cost[cix].t_exit);
                    seg[cix].bql += (uint64_t)(t_post_bql - t_pre_bql);
                    seg[cix].svc += (uint64_t)(t_post_svc - t_post_bql);
                    seg[cix].out += (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t_post_svc);
                    {
                        uint64_t bq = (uint64_t)(t_post_bql - t_pre_bql);
                        uint64_t sv = (uint64_t)(t_post_svc - t_post_bql);
                        bycls[icls].n++; bycls[icls].bql += bq; bycls[icls].fn += sv;
                        if (icls == 2) {
                            uint64_t tot = bq + sv;
                            iar_hist[tot < 10000 ? 0 : tot < 50000 ? 1 : tot < 200000 ? 2 : 3]++;
                        }
                        if (r == HENGE_EXIT_SYSREG_EXT) {
                            uint64_t env = (uint64_t)(t_post_svc - cost[cix].t_exit) + (uint64_t)(t_pre_bql - cost[cix].t_exit);
                            env_sum[cix] += env; env_n[cix]++;
                            res_sum[cix] += env - (uint64_t)(t_post_svc - t_pre_bql) - (uint64_t)(t_pre_bql - cost[cix].t_exit);
                        }
                    }
                    if (((cost[cix].n & 0x3ff) == 0) && getenv("HENGE_COST")) {
                        static int64_t last2[HV_MAX_CPUS_SHIM];
                        int64_t now_us = g_get_monotonic_time();
                        if (now_us - last2[cix] >= 2000000) {
                            last2[cix] = now_us;
                            fprintf(stderr, "henge-seg: cpu%u in=%llums bql=%llums svc=%llums out=%llums\n",
                                    cix,
                                    (unsigned long long)(seg[cix].in / 1000000),
                                    (unsigned long long)(seg[cix].bql / 1000000),
                                    (unsigned long long)(seg[cix].svc / 1000000),
                                    (unsigned long long)(seg[cix].out / 1000000));
                            henge_seam_dump();
                            for (int k = 0; k < 8; k++)
                                if (bycls[k].n)
                                    fprintf(stderr, "henge-cls: %d n=%llu bql_avg=%lluns fn_avg=%lluns\n",
                                            k, (unsigned long long)bycls[k].n,
                                            (unsigned long long)(bycls[k].bql / bycls[k].n),
                                            (unsigned long long)(bycls[k].fn / bycls[k].n));
                            fprintf(stderr, "henge-env: cpu%u n=%llu env_avg=%lluns res_avg=%lluns "
                                    "iar_hist %llu/%llu/%llu/%llu\n", cix,
                                    (unsigned long long)env_n[cix],
                                    (unsigned long long)(env_sum[cix] / (env_n[cix] ? env_n[cix] : 1)),
                                    (unsigned long long)(res_sum[cix] / (env_n[cix] ? env_n[cix] : 1)),
                                    (unsigned long long)iar_hist[0], (unsigned long long)iar_hist[1],
                                    (unsigned long long)iar_hist[2], (unsigned long long)iar_hist[3]);
                        }
                    }
                }
            }
            bql_lock();
            if (dump_wanted) {
                uint32_t pstate = ARM_CPU(cs)->env.uncached_cpsr;
                fprintf(stderr, "henge-exitdump: cpu%u t=%lldus line=%x I=%u F=%u halted=%d\n",
                        cix, (long long)g_get_monotonic_time(),
                        ARM_CPU(cs)->env.irq_line_state,
                        (pstate >> 7) & 1, (pstate >> 6) & 1, cs->halted);
                henge_gicv2_dump_state(cix);
            }
            /* ------------------------------ */

            /* No line copy before dispatch: henge_dispatch_exit's own work
             * (parking, halting, kick handling) needs no snapshot, and the
             * engine re-reads the level when it is next entered. */
            henge_dispatch_exit(cs, r);
        }
    } while (!cs->unplug || cpu_can_run(cs));

    /*
     * Bridge, step 2 of 2: publish registers back so the monitor, gdbstub and
     * "info registers" see what the guest actually did.
     */
    hv_engine_save_state(&ARM_CPU(cs)->env, cpu);

    cpu_thread_signal_destroyed(cs);
    bql_unlock();
    rcu_unregister_thread();
    return NULL;
}

static void henge_start_vcpu_thread(CPUState *cs)
{
    char thread_name[VCPU_THREAD_NAME_SIZE];
    HvCpu *cpu;

    /*
     * Per-vCPU engine state.  Must use the _index variant: hv_cpu_reset()
     * hardcodes index 0 and would make every vCPU alias m->cpus[0].
     *
     * Done here rather than in the thread function because
     * henge_kick_vcpu_thread() may run before the thread does, and it needs
     * cs->opaque to be valid.
     */
    arm_set_irq_line_hook(henge_irq_line_note);
    cpu = hv_engine_cpu_new(henge_accel_machine(), cs->cpu_index);
    if (!cpu) {
        error_report("henge: cannot allocate engine state for cpu %d",
                     cs->cpu_index);
        exit(1);
    }
    hv_engine_cpu_set_mpidr(cpu, ARM_CPU(cs)->mp_affinity);

    /*
     * Tell the translator what this CPU model actually advertises.
     *
     * The engine's translator implements ARMv8.1 atomics unconditionally, so
     * without this a guest running on a model whose ID_AA64ISAR0.ATOMIC reads
     * zero gets LSE executed instead of UNDEF -- wider than the architecture,
     * and a divergence from TCG that `work/probe/lse.S` measures directly.
     *
     * Read from QEMU's ID registers rather than from the engine's constants:
     * sysreg_external forwards the ID group, so QEMU's value is what the guest
     * sees and therefore the only correct input.
     *
     * Idempotent across CPUs: every CPU of a machine carries the same model, and
     * setting it per vCPU keeps it right even if that ever stops being true.
     */
    /*
     * LSE gate: ATTEMPTED AND REVERTED.
     *
     * The translator implements ARMv8.1 atomics unconditionally, and QEMU's
     * ID_AA64ISAR0.ATOMIC for this tree's -cpu max is 0, so the guest is told
     * "no LSE" while the engine would still execute it -- measured with
     * work/probe/lse.S (LSE-OK on henge, UNDEF on TCG).  Calling
     * hv_engine_set_lse(m, cpu_isar_feature(aa64_lse, ...)) closed that gap and
     * made the probe match TCG, but it also stopped the Linux baseline booting
     * at all (no serial output, killed at timeout), and the boot returns as
     * soon as the gate is forced back on:
     *
     *     hv_engine_set_lse(m, 0) -> no output, dead
     *     hv_engine_set_lse(m, 1) -> userspace alive, END=18.76
     *
     * So the guest really does execute something the gate classifies as
     * LSE-class on a CPU model that claims no LSE, or the two ID views disagree
     * (cpu_isar_feature vs. what the seam forwards).  Both are worth chasing,
     * neither is settled, and a working baseline is worth more than a
     * fidelity fix that bricks it.  Left off, and recorded rather than hidden.
     */
    /*
     * HV_NO_LSE: drive the gate from the CPU model instead of forcing it on.
     * Same getenv-in-the-accelerator style as the engine's own debug knobs, and
     * here for the same reason: the alternative is a rebuild per bisect step,
     * and this needs to be bisected on the phone.
     */
    hv_engine_set_lse(henge_accel_machine(),
                      getenv("HV_NO_LSE")
                          ? cpu_isar_feature(aa64_lse, ARM_CPU(cs)) != 0
                          : 1);

    cs->opaque = cpu;

    /*
     * Publish the CPUState and switch the engine to read-through: from here on
     * every interrupt decision it makes asks QEMU's flag instead of its own
     * copied level.  Must happen before the thread starts, or the first blocks
     * would consult a copy.
     */
    henge_engine_register_cpu(henge_accel_machine(), cpu, cs);
    hv_engine_set_irq_hook(henge_accel_machine(), henge_irq_line_get, NULL);

    snprintf(thread_name, VCPU_THREAD_NAME_SIZE, "CPU %d/Henge", cs->cpu_index);
    qemu_thread_create(cs->thread, thread_name, henge_cpu_thread_fn, cs,
                       QEMU_THREAD_JOINABLE);
}

/*
 * Publish the CPUState behind an engine vCPU.  Defined here rather than in
 * henge-engine.c because that file cannot see CPUState; it only stores the
 * callback (hv_engine_set_irq_hook).
 */
void henge_engine_register_cpu(HvMachine *m, HvCpu *cpu, CPUState *cs)
{
    (void)m;
    (void)cpu; /* HvCpu is opaque here; its index is cs->cpu_index by
                * construction -- hv_engine_cpu_new(m, cs->cpu_index) below
                * sets it, and the hook is called back with that same index. */
    if (!cs || (unsigned)cs->cpu_index >= HENGE_SEAM_MAX_VCPUS) {
        return;
    }
    qatomic_set(&henge_seam_cs[cs->cpu_index], cs);
}

static void henge_kick_vcpu_thread(CPUState *cs)
{
    if (!qemu_cpu_is_self(cs)) {
        HvCpu *cpu = henge_cpu_of(cs);
        if (cpu) {
            henge_irq_push(cs, 1);
            /*
             * Pure wake: no data travels with a kick any more.
             *
             * It used to push a line snapshot first ("a wake with a stale line
             * just puts it back to sleep").  That was the wrong fix for a real
             * symptom: the engine now reads cs->interrupt_request itself
             * (irq_line_get), so the block the wake causes sees the level as of
             * *its own* start, which is strictly fresher than anything we could
             * snapshot here -- and there is no stale copy left to go back to
             * sleep on.  What a kick has to guarantee is only that the vCPU
             * stops waiting and looks, which is what hv_cpu_wake() does.
             */
            hv_cpu_wake(cpu);
            /*
             * A kick alone does not bring the engine back: hv_cpu_wake() sets
             * the engine's exit_req, which run_loop() consumes as "let another
             * CPU have a turn" and then carries on executing.  So a vCPU with
             * no reason of its own to leave ignores every host request --
             * pause, shutdown, SIGTERM -- and the host waits for it forever.
             * That is exactly what "reboot: Power down" followed by a QEMU that
             * outlives twenty minutes of SIGTERM looked like.
             *
             * cs->stop is QEMU saying "stop executing now" (pause_all_vcpus,
             * vm_stop).  Translate it into the engine's one interruptible
             * exit, which it tests at the top of every loop iteration.
             */
            if (cs->stop) {
                hv_engine_cpu_request_stop(cpu);
            }
        }
    }
}

extern uint64_t henge_engine_pc[8];
extern uint64_t henge_engine_daif[8];

void henge_debug_dump_code(int cpu_index)
{
    CPUState *cs = qemu_get_cpu(cpu_index);
    if (cs && cs->opaque && cpu_index >= 0 && cpu_index < 8) {
        hv_engine_dump_code((HvCpu *)cs->opaque, henge_engine_pc[cpu_index]);
    }
}

/* Live engine-side PC/DAIF, read by the GIC alarm diagnostic.  Kept as a call
 * rather than an extern array so the arm-softmmu object that reads it does not
 * have to link the engine. */
void henge_engine_pc_daif(int cpu_index, uint64_t *pc, uint64_t *daif)
{
    if (!pc || !daif) {
        return;
    }
    if (cpu_index < 0 || cpu_index >= 8) {
        *pc = 0;
        *daif = 0;
        return;
    }
    *pc = henge_engine_pc[cpu_index];
    *daif = henge_engine_daif[cpu_index];
}

static bool henge_vcpu_thread_is_idle(CPUState *cs)
{
    if (henge_auth_active()) {
        int ci = (int)cs->cpu_index;
        /* 引擎 GIC 的线断言即"有活可干"（旗级、与 PSTATE.I 无关）；
           take 与否由引擎注入时按 guest 的 mask 决定——masked-wfi-poll 是合法惯用法。 */
        if (henge_auth_line(ci, 0) || henge_auth_line(ci, 1)) return false;
    }
    return cs->halted;
}

/* Registers: QEMU is the reference on reset/init, the engine is afterwards. */
static void henge_cpu_synchronize_state(CPUState *cs)
{
    HvCpu *cpu = henge_cpu_of(cs);
    if (cpu) {
        hv_engine_save_state(&ARM_CPU(cs)->env, cpu);
    }
}

static void henge_cpu_synchronize_post_init(CPUState *cs)
{
    HvCpu *cpu = henge_cpu_of(cs);
    if (cpu) {
        hv_engine_load_state(cpu, &ARM_CPU(cs)->env);
    }
}

static bool henge_cpu_ops_target_realize(CPUState *cs, Error **errp)
{
    if (object_dynamic_cast(OBJECT(cs), TYPE_ARM_CPU) == NULL) {
        error_setg(errp, "henge accelerator supports aarch64 CPUs only");
        return false;
    }
    return true;
}

/*
 * Copy the calling thread's vCPU interrupt line into the engine.
 *
 * Lives here rather than in henge-accel.c because it needs CPU_INTERRUPT_HARD
 * *and* CPU_INTERRUPT_FIQ, and FIQ is defined in target/arm/cpu.h -- the
 * accelerator's common code may not include a per-target header.  This TU
 * already does, for arm_handle_psci_call().
 *
 * Called from henge_mmio_forward() right after a device access returns.  A
 * GICv2 SGI is an MMIO write, and a CPU that IPIs itself never gets a kick
 * (generic_handle_interrupt() skips qemu_cpu_kick() when is_self, and our kick
 * is the only other place that copies the line), so without this the guest
 * keeps running with a stale line past the point where it should have taken
 * the interrupt.  Measured as a 26 s / 89 s RCU stall under GICv2 + nohz that
 * TCG does not have.
 */
void henge_sync_irq_current(void)
{
    /*
     * B3: an MMIO callback runs on the vCPU thread from inside the engine, and
     * a device touched there can raise an interrupt the engine would not see
     * until it left.  Republish for the CPU that is running this callback.
     */
    /* C4: site 2 退役（MMIO 后不再 push）；线变化由 arm_cpu_set_irq 的 O1 钩子
       和 GIC update 的 O2 钩子覆盖。 */
    /*
     * Nothing to do, deliberately.
     *
     * This used to copy the line because an MMIO callback runs on the vCPU
     * thread from inside the engine, and a device touched there could raise an
     * interrupt that the engine would otherwise not see until it left.  With
     * read-through that ordering problem does not exist: the device wrote
     * QEMU's state, and QEMU's state is exactly what the engine consults at the
     * next block boundary -- same thread, same instant, nothing to publish.
     *
     * Kept as a symbol because the MMIO path calls it unconditionally and this
     * is the seam's documented no-op, not an oversight.
     */
}

/*
 * The QEMU half of henge_irq's report, for the same reason the seam hook
 * lives in this file: CPU_INTERRUPT_HARD/FIQ are target/arm macros.
 *
 * Deliberately reads the same two bits the seam hook reads, not a
 * re-derivation, so "in sync" means exactly "the last sync had nothing to
 * change" -- the only reading that can be used to blame the copy.
 */
void henge_irq_report(CPUState *cs, int *irq, int *fiq)
{
    if (!cs || !henge_enabled()) {
        *irq = *fiq = -1;
        return;
    }
    /*
     * Report the physical line (env.irq_line_state), the same source
     * the seam hook feeds the engine, so this command compares like with
     * like.  cs->interrupt_request is deliberately NOT used: it is a latch that
     * arm_cpu_exec_interrupt() would consume under TCG but never does here, so
     * it can read 1 long after its interrupt was delivered -- which is exactly
     * the confusion this command exists to resolve.  henge_irq prints it as a
     * separate column instead.
     */
    *irq = !!(ARM_CPU(cs)->env.irq_line_state & CPU_INTERRUPT_HARD);
    *fiq = !!(ARM_CPU(cs)->env.irq_line_state & CPU_INTERRUPT_FIQ);
}

static void henge_accel_ops_class_init(ObjectClass *oc, const void *data)
{
    AccelOpsClass *ops = ACCEL_OPS_CLASS(oc);

    ops->create_vcpu_thread = henge_start_vcpu_thread;
    ops->kick_vcpu_thread = henge_kick_vcpu_thread;
    ops->cpu_thread_is_idle = henge_vcpu_thread_is_idle;
    ops->handle_interrupt = generic_handle_interrupt;

    ops->synchronize_state = henge_cpu_synchronize_state;
    ops->synchronize_post_init = henge_cpu_synchronize_post_init;
    ops->synchronize_post_reset = henge_cpu_synchronize_post_init;

    ops->cpu_target_realize = henge_cpu_ops_target_realize;
}

static const TypeInfo henge_accel_ops_type = {
    .name = ACCEL_OPS_NAME("henge"),
    .parent = TYPE_ACCEL_OPS,
    .class_init = henge_accel_ops_class_init,
    .abstract = true,
};
module_obj(ACCEL_OPS_NAME("henge"));

static void henge_accel_ops_register_types(void)
{
    type_register_static(&henge_accel_ops_type);
}

type_init(henge_accel_ops_register_types);
