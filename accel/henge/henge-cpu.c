/*
 * Henge accelerator: the QEMU-side half of the bridge (registers)
 *
 * QEMU's CPUARMState and the engine's HvCpu are two representations of the
 * same architectural state.  This file moves one into the other.  Direction
 * matters and is not symmetric:
 *
 *   reset  ->  QEMU is authoritative.  arm_load_kernel() wrote the entry point
 *              into env->pc AFTER arm_cpu_reset_hold(), so the only place the
 *              entry point exists is QEMU's env.  load_state() reads it.
 *   run    ->  the engine is authoritative.  save_state() publishes back so
 *              the monitor, the gdbstub and "info registers" see reality.
 *
 * Why this file is separate from henge-engine.c: only this one may include
 * both worlds' headers, and it needs the HvCpu *layout* (2.2 MB of inline TLB
 * tables) while the machine side needs engine/core/machine.h, which drags in
 * the engine's jit_region.h.  Keeping them apart means QEMU's build never has
 * engine/core on its include path.
 *
 * What is deliberately NOT carried yet (see the TODO at the bottom):
 * EL2/EL3 state, the generic timer's CNTV* registers, GIC system registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "system/henge-engine.h"
#include "system/henge-accel.h"
#include "target/arm/cpu.h"
#include "target/arm/cpregs.h"
#include "target/arm/internals.h"   /* arm_handle_psci_call */
#include "target/arm/arm-powerctl.h"  /* arm_get_cpu_by_id */
#include "qemu/timer.h"
#include "qemu/host-utils.h"   /* cp_regs, ENCODE_AA64_CP_REG, read_raw_cp_reg */

#include "engine/core/cpu.h"

/* HENGE_COST: seam 内部两段（lookup / fn）的累计，以及按 sysreg 类别的计数。
   供 henge-accel-ops.c 每 2 s 打印（五段计时的中间两段）。 */
uint64_t henge_seam_lookup_ns, henge_seam_fn_ns;
uint64_t henge_seam_class_n[8], henge_seam_class_ns[8];
uint64_t henge_cntv_sub_n[4], henge_cntv_sub_ns[4]; /* TVAL/CTL/CVAL/CNTVCT */
static const char *const henge_seam_class_name[8] = {
    "sgi1r", "eoir", "iar", "pmr", "ctlr", "cntv", "cntp", "other"
};     /* HvCpu layout; self-contained, includes nothing local */

/* Engine internal, declared here rather than including core/mmu.h (which pulls
 * in core/machine.h and with it core/jit_region.h). */
void hv_tlb_flush(HvCpu *cpu);

/*
 * ABI guard.  include/system/henge-engine.h restates the engine's prototypes
 * for QEMU's benefit; if the engine ever changes one, the assignment below is
 * an incompatible-pointer-types error instead of a silent stack/data
 * corruption three thousand guest instructions later.  This is not paranoia:
 * the first draft of that header had HV_EXIT_HALT = 3, which in core/cpu.h is
 * HV_EXIT_EXCEPTION.
 */
static void henge_abi_check(void)
{
    int (*add_ram)(HvMachine *, uint64_t, uint64_t, void *, int)
        = hv_machine_add_ram;
    int (*run)(HvCpu *) = hv_run;
    void (*wake)(HvCpu *) = hv_cpu_wake;

    (void)add_ram;
    (void)run;
    (void)wake;

    /*
     * One per exit reason.  This is the check that the first draft needed: it
     * declared HV_EXIT_HALT = 3, and 3 in the engine's enum is
     * HV_EXIT_EXCEPTION, so every guest exception would have been reported to
     * QEMU as "the CPU halted".
     */
    _Static_assert(HENGE_EXIT_NONE        == HV_EXIT_NONE,        "exit code drift");
    _Static_assert(HENGE_EXIT_BRANCH      == HV_EXIT_BRANCH,      "exit code drift");
    _Static_assert(HENGE_EXIT_SYSREG      == HV_EXIT_SYSREG,      "exit code drift");
    _Static_assert(HENGE_EXIT_EXCEPTION   == HV_EXIT_EXCEPTION,   "exit code drift");
    _Static_assert(HENGE_EXIT_WFI         == HV_EXIT_WFI,         "exit code drift");
    _Static_assert(HENGE_EXIT_UNDEF       == HV_EXIT_UNDEF,       "exit code drift");
    _Static_assert(HENGE_EXIT_UNSUPPORTED == HV_EXIT_UNSUPPORTED, "exit code drift");
    _Static_assert(HENGE_EXIT_HALT        == HV_EXIT_HALT,        "exit code drift");
    _Static_assert(HENGE_EXIT_FLUSH       == HV_EXIT_FLUSH,       "exit code drift");
    _Static_assert(HENGE_EXIT_FAULT_LOOP  == HV_EXIT_FAULT_LOOP,  "exit code drift");
}

/* PSTATE bits the engine carries in HvCpu.pstate_extra.  These are copied
 * straight across because the engine stores them where SPSR stores them --
 * that is what makes MSR/MRS to DAIF/PAN cheap in translated code. */
#define HENGE_PSTATE_EXTRA \
    (PSTATE_PAN | PSTATE_UAO | PSTATE_SSBS | PSTATE_DIT | PSTATE_TCO)

static CPUARMState *arm_env(const void *p)
{
    return (CPUARMState *)p;
}

int hv_engine_load_state(HvCpu *cpu, const void *arm_env_p)
{
    CPUARMState *env = arm_env(arm_env_p);
    uint64_t ps = pstate_read(env);
    unsigned mode = ps & 0xf;
    unsigned el = (mode >> 2) & 3;
    unsigned spsel = mode & 1;
    int i;

    henge_abi_check();

    if (getenv("HV_EXC_TRACE")) {
        uint32_t ps0 = pstate_read(env);
        unsigned m0 = ps0 & 0xf, e0 = (m0 >> 2) & 3;
        fprintf(stderr, "henge-boot: cpu%u pc=%llx x0=%llx x1=%llx aarch64=%d is_a64=%d "
                "pstate=%08x(pstate_read=%08x mode=%u el=%u daif=%x) engine_el=%u\n",
                cpu->index, (unsigned long long)env->pc,
                (unsigned long long)env->xregs[0],
                (unsigned long long)env->xregs[1],
                (int)env->aarch64, (int)is_a64(env),
                env->uncached_cpsr, ps0, m0, e0, (ps0 >> 6) & 0xf, el);
    }

    /*
     * The engine models EL0 and EL1 only -- there is no EL2/EL3 in its
     * exception model, its TLB tables or its translator.  A guest that starts
     * higher would run with the wrong privilege and fault on the first system
     * register access, so refuse instead of pretending.
     *
     * -M virt already defaults to virtualization=off (vms->virt = false in
     * virt_instance_init), so the ordinary command line never reaches this.
     * It fires for -M virt,virtualization=on, for a CPU model that keeps EL2
     * (has_el2=on), or for a machine that boots at EL3.
     */
    if (el > 1) {
        error_report("henge: guest starts at EL%u; this engine implements "
                     "EL0/EL1 only.", el);
        error_report("henge: drop virtualization=on (or has_el2=on) for this "
                     "machine — the engine has no EL2.");
        return -1;
    }

    /*
     * xregs, not regs.  They are separate arrays in CPUARMState: regs[16] is
     * the AArch32 view (r0-r15, 32-bit) and xregs[32] is the AArch64 one.  The
     * engine translates AArch64 only, so xregs is the whole truth here.
     *
     * Getting this wrong is silent and expensive: everything that reads
     * CPUARMState rather than an HvCpu sees zeroes.  It cost exactly one
     * debugging round -- PSCI's CPU_ON arrived with fn = 0 and came back
     * NOT_SUPPORTED, because arm_handle_psci_call() reads env->xregs[0].
     */
    for (i = 0; i < 31; i++) {
        cpu->x[i] = env->xregs[i];
    }
    cpu->pc = env->pc;

    cpu->el = el;
    cpu->spsel = spsel;
    if (spsel) {
        cpu->sp = env->sp_el[1];
        cpu->sp_el0 = env->sp_el[0];
    } else {
        cpu->sp = env->sp_el[0];
        cpu->sp_el1 = env->sp_el[1];
    }

    cpu->nzcv = ps & 0xf0000000u;
    cpu->daif = ps & PSTATE_DAIF;
    cpu->pstate_extra = ps & HENGE_PSTATE_EXTRA;

    /* Translation inputs.  If these differ from what the current TLB entries
     * were filled under, sctlr_seen = 0 forces every entry to be revalidated
     * instead of trusted.  Cheaper and safer than flushing: load_state runs on
     * reset, where there is nothing worth keeping anyway. */
    cpu->sctlr_el1 = env->cp15.sctlr_el[1];
    cpu->sctlr_seen = 0;
    cpu->tcr_el1 = env->cp15.tcr_el[1];
    cpu->ttbr0_el1 = env->cp15.ttbr0_el[1];
    cpu->ttbr1_el1 = env->cp15.ttbr1_el[1];
    cpu->mair_el1 = env->cp15.mair_el[1];

    /* Everything the guest can read back. */
    cpu->vbar_el1 = env->cp15.vbar_el[1];
    cpu->contextidr_el1 = env->cp15.contextidr_el[1];
    cpu->mdscr_el1 = env->cp15.mdscr_el1;
    cpu->cpacr_el1 = env->cp15.cpacr_el1;
    cpu->tpidr_el1 = env->cp15.tpidr_el[1];
    cpu->tpidr_el0 = env->cp15.tpidr_el[0];
    cpu->tpidrro_el0 = env->cp15.tpidrro_el[0];
    cpu->cntkctl_el1 = env->cp15.c14_cntkctl;
    cpu->el0_cnt = env->cp15.c14_cntkctl & 3;

    /*
     * CNTVOFF_EL2.  Zero on a bare -M virt guest at EL1, which is why it went
     * unnoticed: the engine read its own field, that field was zero, and the
     * virtual counter matched the physical one, as it should when there is no
     * hypervisor.  It stops being zero the moment anything sets it, and then
     * CNTVCT would be wrong by a constant that nothing else in the system
     * knows about -- a silently skewed clock, not a crash.
     *
     * The engine's own CNTVCT path never applied this value before either, so
     * this is the first time the two agree.  Copied from env, where QEMU keeps
     * it, rather than forwarded: it is per-CPU state the engine already has a
     * field for and uses inline.
     */
    cpu->cntvoff = env->cp15.cntvoff_el2;
    cpu->esr_el1 = env->cp15.esr_el[1];
    cpu->far_el1 = env->cp15.far_el[1];
    cpu->elr_el1 = env->elr_el[1];

    for (i = 0; i < 32; i++) {
        cpu->v[i] = ((__uint128_t)env->vfp.zregs[i].d[1] << 64) |
                    env->vfp.zregs[i].d[0];
    }
    cpu->fpcr = env->vfp.fpcr;
    cpu->fpsr = env->vfp.fpsr;

    /* Reset the exclusive monitor and drop translations: after a load_state
     * nothing about the previous epoch is trustworthy. */
    cpu->excl_addr = ~0ull;
    hv_tlb_flush(cpu);

    if (henge_tracing(HENGE_TRACE_ENV)) {
        fprintf(stderr, "henge: load_state pc=0x%016" PRIx64 " x0=0x%016" PRIx64
                " el=%u\n", cpu->pc, cpu->x[0], cpu->el);
    }

    return 0;
}

void hv_engine_save_state(const void *arm_env_p, HvCpu *cpu)
{
    CPUARMState *env = arm_env(arm_env_p);
    uint64_t ps;
    int i;

    for (i = 0; i < 31; i++) {
        env->xregs[i] = cpu->x[i];
    }
    /* The engine keeps the live SP in cpu->sp and the banked one alongside.
     * QEMU keeps both sp_el[0] and sp_el[1] and picks by PSTATE.SP, so rebuild
     * both slots from wherever the engine left them. */
    if (cpu->spsel) {
        env->sp_el[1] = cpu->sp;
        env->sp_el[0] = cpu->sp_el0;
    } else {
        env->sp_el[0] = cpu->sp;
        env->sp_el[1] = cpu->sp_el1;
    }
    env->pc = cpu->pc;

    ps = cpu->nzcv | cpu->daif | (cpu->pstate_extra & HENGE_PSTATE_EXTRA) |
         (cpu->el << 2) | (cpu->spsel ? 1 : 0);
    pstate_write(env, ps);

    env->cp15.sctlr_el[1] = cpu->sctlr_el1;
    env->cp15.tcr_el[1] = cpu->tcr_el1;
    env->cp15.ttbr0_el[1] = cpu->ttbr0_el1;
    env->cp15.ttbr1_el[1] = cpu->ttbr1_el1;
    env->cp15.mair_el[1] = cpu->mair_el1;
    env->cp15.vbar_el[1] = cpu->vbar_el1;
    env->cp15.contextidr_el[1] = cpu->contextidr_el1;
    env->cp15.mdscr_el1 = cpu->mdscr_el1;
    env->cp15.cpacr_el1 = cpu->cpacr_el1;
    env->cp15.tpidr_el[1] = cpu->tpidr_el1;
    env->cp15.tpidr_el[0] = cpu->tpidr_el0;
    env->cp15.tpidrro_el[0] = cpu->tpidrro_el0;
    env->cp15.c14_cntkctl = cpu->cntkctl_el1;
    env->cp15.cntvoff_el2 = cpu->cntvoff;
    env->cp15.esr_el[1] = cpu->esr_el1;
    env->cp15.far_el[1] = cpu->far_el1;
    env->elr_el[1] = cpu->elr_el1;

    for (i = 0; i < 32; i++) {
        env->vfp.zregs[i].d[0] = (uint64_t)cpu->v[i];
        env->vfp.zregs[i].d[1] = (uint64_t)(cpu->v[i] >> 64);
    }
    env->vfp.fpcr = cpu->fpcr;
    env->vfp.fpsr = cpu->fpsr;
}

/*
 * TODO before this can be called a port rather than a demo:
 *   - EL2/EL3 state (only reachable once the engine models them at all)
 *   - CNTV_CTL/CNTV_CVAL/CNTV_TVAL and CNTPCT, once QEMU owns the timer:
 *     the engine's time base is the host's CNTVCT scaled to 24 MHz
 *     (engine/compat/plat_linux.c), while QEMU's -M virt advertises a 62.5 MHz
 *     CNTFRQ, so today the two clocks disagree and any guest that calibrates
 *     its delay loop against CNTFRQ will drift.
 *   - GICv3 system registers (ICC_*), which currently reach nothing.
 */

/* ------------------------------------------------------------------ */
/* The system-register forwarder                                       */
/* ------------------------------------------------------------------ */

/*
 * Why this exists, in one sentence: the engine models the ARMv8 system
 * registers a hypervisor needs, and QEMU models the rest -- GICv3's CPU
 * interface (ICC_*), the generic timer's compare registers (CNTV_CVAL and
 * friends), and whatever a device adds later.  Neither list is a subset of the
 * other, and guessing which one owns a register by its encoding is exactly the
 * kind of table that rots.
 *
 * The engine therefore gives up on the registers it does not know: instead of
 * injecting UNDEF it leaves the block with HENGE_EXIT_SYSREG_EXT, and this file
 * answers from QEMU's own table.  That table is cpu->cp_regs, populated by the
 * GIC and the timer core at realize time with the same readfn/writefn the TCG
 * path would call -- so GIC semantics (priority, group, PMR comparison, the
 * active-priority stack) never get reimplemented here.  This is the whole
 * reason the GIC stops being a two-week job: the control plane was already
 * working through the MMIO catch-all, and the CPU interface turns out to be a
 * register-table lookup, not a device model.
 */

/*
 * GUEST semantics, not raw semantics -- and the difference is not cosmetic.
 *
 * QEMU exports read_raw_cp_reg() (and keeps write_raw_cp_reg() static), but
 * both are the *migration* path: raw means "move the storage, do not run the
 * side effects".  A guest access must do the opposite.  CNTV_CVAL_EL0 is the
 * clean example, and it is the one that made this a bug:
 *
 *     .writefn = gt_virt_cval_write, .raw_writefn = raw_write
 *
 * Writing the CVAL through raw_writefn stores the number and never calls
 * gt_recalc_timer(), so the host's timer is never armed and the interrupt the
 * guest asked for never arrives -- with every register readback looking
 * perfectly correct.  This was found only by a closed-loop probe (program a
 * deadline, wait for the IRQ); no amount of comparing register values would
 * have shown it.
 *
 * So: writefn first, raw_writefn only as a fallback for registers that have no
 * guest-side write.  Same reason on the read side: readfn can compute ISTATUS
 * or claim an interrupt.
 */
static uint64_t henge_cpreg_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    if (ri->type & ARM_CP_CONST) {
        return ri->resetvalue;
    }
    if (ri->readfn) {
        return ri->readfn(env, ri);
    }
    if (ri->raw_readfn) {
        return ri->raw_readfn(env, ri);
    }
    return raw_read(env, ri);
}

static void henge_cpreg_write(CPUARMState *env, const ARMCPRegInfo *ri,
                              uint64_t value)
{
    if (ri->type & ARM_CP_CONST) {
        return;                       /* writes to a constant are ignored */
    }
    if (ri->writefn) {
        ri->writefn(env, ri, value);
    } else if (ri->raw_writefn) {
        ri->raw_writefn(env, ri, value);
    } else {
        raw_write(env, ri, value);
    }
}

/*
 * Answer one pending MRS/MSR.  Called with the BQL held, because a cpreg's
 * accessfn and its read/writefn are allowed to touch device state (the GIC's
 * are: ICC_IAR1_EL1 claims an interrupt and moves the active-priority stack).
 */
static void henge_service_sysreg(CPUState *cs, HvCpu *cpu)
{
    int64_t st0 = getenv("HENGE_COST") ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    ARMCPU *acpu = ARM_CPU(cs);
    CPUARMState *env = &acpu->env;
    const ARMCPRegInfo *ri;
    uint32_t reg = 0, key;
    int rt = 0, is_write = 0, el = 1;
    uint64_t pc = 0, value = 0;
    CPAccessResult ar;

    if (!hv_engine_sysreg_pending(cpu, &reg, &rt, &is_write, &pc, &value, &el)) {
        return;
    }

    /* The engine packs op0:op1:crn:crm:op2 into 16 bits (see its R() macro).
       QEMU's key is the same five fields in its own arrangement. */
    key = ENCODE_AA64_CP_REG(reg >> 14, (reg >> 11) & 7, (reg >> 7) & 15,
                             (reg >> 3) & 15, reg & 7);
    ri = get_arm_cp_reginfo(acpu->cp_regs, key);
    if (!ri) {
        /*
         * Not in QEMU's table either.  Two different architectural answers,
         * and using the wrong one is a guest-visible bug in both directions:
         *
         *   ID space (op0=3, CRn=0): an unimplemented ID register READS AS
         *   ZERO.  It must not UNDEF -- a guest probing "do I have FEAT_X?"
         *   would take an exception instead of getting "no".  This is also
         *   what the engine answered before the seam existed, so nothing
         *   regresses for the registers QEMU simply does not register.
         *
         *   Everything else: UNDEF, which is what the engine would have done
         *   on its own.  A guest must not be told an unimplemented register
         *   exists.
         */
        if (!is_write && ((reg >> 14) == 3 && ((reg >> 7) & 15) == 0)) {
            hv_engine_sysreg_resume(cpu, 0, 1);
            return;
        }
        hv_engine_sysreg_resume(cpu, 0, 0);
        if (henge_tracing(HENGE_TRACE_SYSREG)) {
            fprintf(stderr, "henge: unhandled %s S%u_%u_C%u_C%u_%u at 0x%"
                    PRIx64 " (not in cp_regs)\n",
                    is_write ? "MSR" : "MRS", reg >> 14, (reg >> 11) & 7,
                    (reg >> 7) & 15, (reg >> 3) & 15, reg & 7, pc);
        }
        return;
    }

    if (st0) {
        henge_seam_lookup_ns += (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - st0);
    }
    /*
     * Name resolution is done; now the same three checks QEMU's own access
     * path makes, in the same order, because skipping them is invisible in a
     * smoke test and wrong in a guest:
     *
     *   1. PL.  ri->access has one bit per (EL, direction).  Without this an
     *      EL0 read of a PL1 register (MPIDR, CNTFRQ, ID_AA64*) would return
     *      the value instead of UNDEF -- a privilege check that silently
     *      passes.  The EL comes from the engine, not from env.
     *   2. accessfn.  This is where a register refuses on its own terms --
     *      ICC_* with ICC_SRE_EL1 disabled, for instance, must UNDEF here or
     *      the guest is told a sysreg interface exists when it is not enabled.
     *   3. read/writefn.  read_raw_cp_reg covers all three storage shapes:
     *      ARM_CP_CONST -> resetvalue, raw_readfn, readfn, then raw_read
     *      through fieldoffset.  That is why the ID registers (CONST) and
     *      CNTFRQ (a field in env.cp15) both work through this one call.
     */
    if (!cp_access_ok(el, ri, !is_write)) {
        if (henge_tracing(HENGE_TRACE_SYSREG)) {
            fprintf(stderr, "henge: %s S%u_%u_C%u_C%u_%u at 0x%" PRIx64
                    " denied at EL%d (access=0x%x)\n",
                    is_write ? "MSR" : "MRS", reg >> 14, (reg >> 11) & 7,
                    (reg >> 7) & 15, (reg >> 3) & 15, reg & 7, pc, el,
                    ri->access);
        }
        hv_engine_sysreg_resume(cpu, 0, 0);   /* UNDEF, as the architecture says */
        return;
    }

    if (getenv("HENGE_AUTH_TRACE") && is_write) {
        unsigned crn = (reg >> 7) & 15, crm = (reg >> 3) & 15, op2 = reg & 7;
        if (crn == 14 && (crm == 3 || crm == 2))
            fprintf(stderr, "auth-cntv: MSR crn=%u crm=%u op2=%u v=%llx\n",
                    crn, crm, op2, (unsigned long long)value);
    }
    ar = CP_ACCESS_OK;
    if (ri->accessfn) {
        ar = ri->accessfn(env, ri, !is_write);
    }
    if (ar != CP_ACCESS_OK) {
        /*
         * A refusal here ought to be a trap to a higher EL carrying a
         * syndrome, not a UNDEF.  For the registers this seam currently
         * carries (ICC_*, ID group, the timer compares) a trap and a UNDEF
         * are the same thing to a guest with no EL2, and trapping properly
         * needs the engine's exception machinery rather than a return code.
         * Recorded as a known gap, not papered over: HENGE_DEBUG_SYSREG says
         * which register it was.
         */
        if (henge_tracing(HENGE_TRACE_SYSREG)) {
            fprintf(stderr, "henge: %s %s at 0x%" PRIx64
                    " refused by accessfn (%d) at EL%d\n",
                    is_write ? "MSR" : "MRS", ri->name, pc, (int)ar, el);
        }
        hv_engine_sysreg_resume(cpu, 0, 0);
        return;
    }

    /* ICC_IAR1_EL1 = S3_0_C12_C12_0, ICC_EOIR1_EL1 = S3_0_C12_C12_1. */
    int is_icc_iar1  = !is_write && (reg >> 14) == 3 && ((reg >> 11) & 7) == 0 &&
                       ((reg >> 7) & 15) == 12 && ((reg >> 3) & 15) == 12 &&
                       (reg & 7) == 0;
    int is_icc_eoir1 = is_write  && (reg >> 14) == 3 && ((reg >> 11) & 7) == 0 &&
                       ((reg >> 7) & 15) == 12 && ((reg >> 3) & 15) == 12 &&
                       (reg & 7) == 1;

    /* ICC op 直方图：SGI1R 到底在不在、什么编码，用计数说话。 */
    {
        static uint64_t icc_ops[8];
        unsigned crn = (reg >> 7) & 15, crm = (reg >> 3) & 15, op2 = reg & 7;
        int b = 7;
        if (crn == 12 && crm == 12) {
            if (op2 == 0) b = 0;        /* IAR1 */
            else if (op2 == 1) b = 1;   /* EOIR1 */
            else if (op2 == 5) b = 2;   /* SGI1R */
            else if (op2 == 6) b = 3;   /* ASGI1R */
            else if (op2 == 4) b = 4;   /* CTLR */
            else if (op2 == 7) b = 5;   /* IGRPEN1 */
        } else if (crn == 4 && crm == 6) b = 6; /* PMR */
        icc_ops[b]++;
        if ((icc_ops[b] & 0xff) == 0) {
            fprintf(stderr, "henge-icc-ops: iar=%llu eoir=%llu sgi1r=%llu asgi1r=%llu "
                    "ctlr=%llu igrpen=%llu pmr=%llu other=%llu last_other=0x%x %s\n",
                    (unsigned long long)icc_ops[0], (unsigned long long)icc_ops[1],
                    (unsigned long long)icc_ops[2], (unsigned long long)icc_ops[3],
                    (unsigned long long)icc_ops[4], (unsigned long long)icc_ops[5],
                    (unsigned long long)icc_ops[6], (unsigned long long)icc_ops[7],
                    reg >> 5, is_write ? "W" : "R");
        }
        if (b == 7 && (icc_ops[7] % 512) == 0) {
            fprintf(stderr, "henge-icc-other: op0=%u op1=%u crn=%u crm=%u op2=%u %s\n",
                    reg >> 14, (reg >> 11) & 7, (reg >> 7) & 15, (reg >> 3) & 15, reg & 7,
                    is_write ? "W" : "R");
        }
    }
    if (henge_gic_instr_active()) {
        /* 影子镜像 ICC：写走 shadow 的 icc_write；读（IAR）让 shadow 走完自己的 claim。
           只在 SHADOW 态：authority 的 ICC 走引擎，且拿影子对照就是和死状态比。 */
        if (is_write) {
            uint64_t sv = value;
            henge_shadow_icc(cpu, reg, 1, &sv);
            if (getenv("HENGE_LPI_TRACE") && is_icc_eoir1 && (value & 0xffffff) >= 8192)
                fprintf(stderr, "lpi-trace: shadow eoir intid=%llu t=%lld\n",
                        (unsigned long long)(value & 0xffffff),
                        (long long)qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
        } else {
            uint64_t sv = 0;
            henge_shadow_icc(cpu, reg, 0, &sv);
            if (getenv("HENGE_LPI_TRACE") && is_icc_iar1 && (sv & 0xffffff) >= 8192)
                fprintf(stderr, "lpi-trace: shadow iar intid=%llu t=%lld\n",
                        (unsigned long long)(sv & 0xffffff),
                        (long long)qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
        }
    }
    int64_t fn0 = getenv("HENGE_COST") ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    if (is_write) {
        int line_before = !!(env->irq_line_state & CPU_INTERRUPT_HARD);
        henge_cpreg_write(env, ri, value);
        if (is_icc_eoir1) {
            hv_engine_trace_irq(cpu, HV_ENGINE_IT_EOIR, pc, cpu->daif, line_before, (int)(value & 0xffff));
        }
        hv_engine_sysreg_resume(cpu, 0, 1);
    } else {
        uint64_t rv = henge_cpreg_read(env, ri);
        if (is_icc_iar1) {
            hv_engine_trace_irq(cpu, HV_ENGINE_IT_IAR, pc, cpu->daif, 0, (int)(rv & 0xffff));
        }
        hv_engine_sysreg_resume(cpu, rv, 1);
    }

    if (fn0) {
        uint64_t d = (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - fn0);
        henge_seam_fn_ns += d;
        unsigned crn = (reg >> 7) & 15, crm = (reg >> 3) & 15, op2 = reg & 7;
        int cl = 7;
        if (crn == 12 && crm == 12 && op2 == 5) cl = 0;       /* ICC_SGI1R */
        else if (crn == 12 && crm == 12 && op2 == 1) cl = 1;  /* ICC_EOIR1 */
        else if (crn == 12 && crm == 12 && op2 == 0) cl = 2;  /* ICC_IAR1 */
        else if (crn == 4 && crm == 6) cl = 3;                /* ICC_PMR/CTLR */
        else if (crn == 12) cl = 4;                            /* other ICC */
        else if (crn == 14 && crm == 3) cl = op2 == 2 ? 5 : 5; /* CNTV_* (op2 细分见 cntv_sub) */
        else if (crn == 14 && crm == 2) cl = 6;               /* CNTP */
        henge_seam_class_n[cl]++;
        henge_seam_class_ns[cl] += d;
        if (crn == 14 && crm == 3) { int k = op2 <= 2 ? op2 : 3; henge_cntv_sub_n[k]++; henge_cntv_sub_ns[k] += d; }
        else if (crn == 14 && crm == 0 && op2 == 2) { henge_cntv_sub_n[3]++; henge_cntv_sub_ns[3] += d; }
    }
    /* 影子 settle 点 #2：exit 完成（QEMU 服务与影子镜像都已落地，BQL 区内一致快照）。 */
    if (henge_gic_instr_active()) {
        static int dumped;
        int q = !!(env->irq_line_state & CPU_INTERRUPT_HARD);
        int bad = henge_shadow_settle(cs->cpu_index, q);
        if (bad && q && henge_gic_hppi_is_lpi(cs->cpu_index)) {
            /* 范围外 LPI 分类：若有它而 settle 仍 bad → 钉住失效或新类。 */
            static uint64_t lpi_seen;
            lpi_seen++;
            if ((lpi_seen & 0xff) == 1)
                fprintf(stderr, "henge-lpi-seen: cpu%d count=%llu (settle bad; scope check)\n",
                        cs->cpu_index, (unsigned long long)lpi_seen);
        }
        if (bad) {
            static int nb;
            henge_shadow_lpi_diff(cs->cpu_index);
            if ((++nb % 500) == 0) {
                fprintf(stderr, "henge-settle-late: bad#%d\n", nb);
                henge_shadow_bucket_dump();
                henge_gic_dump(cs->cpu_index);
            }
        }
        if (bad && dumped < 4) {
            dumped++;
            henge_shadow_bucket_dump();
            henge_gic_dump(cs->cpu_index);
        }
    }
    /* SGI1R settle 元组：只在 SGI1R/ASGI1R 写之后、第一次几例，打 bit1 双侧。 */
    if (henge_gic_instr_active() && is_write) {
        static int sgi_dumped;
        unsigned c12 = (reg >> 7) & 15, m12 = (reg >> 3) & 15, o2 = reg & 7;
        if (c12 == 12 && m12 == 12 && (o2 == 5 || o2 == 6) && sgi_dumped < 6) {
            sgi_dumped++;
            fprintf(stderr, "henge-sgi-tuple: writer_cpu%d value=0x%llx\n",
                    cs->cpu_index, (unsigned long long)value);
            henge_shadow_bucket_dump();
            henge_gic_dump(cs->cpu_index);
        }
    }
    if (henge_tracing(HENGE_TRACE_SYSREG)) {
        unsigned r_crn = (reg >> 7) & 15, r_crm = (reg >> 3) & 15;
        unsigned r_op2 = reg & 7;

        fprintf(stderr, "henge: cpu%d %s S%u_%u_C%u_C%u_%u at 0x%" PRIx64
                " -> %s", cs->cpu_index, is_write ? "MSR" : "MRS",
                reg >> 14, (reg >> 11) & 7, r_crn, r_crm, r_op2, pc,
                ri->name);
        /*
         * ICC_* needs three extra numbers, and they are not decoration.
         *
         * The GICv3 CPU interface is banked by security state, and the bank a
         * write lands in is decided from CPUARMState: gicv3_use_ns_bank()
         * reads arm_is_secure_below_el3(), icc_bpr_write() looks at
         * arm_current_el().  Under this accelerator CPUARMState is only
         * refreshed at synchronisation points, so "which bank did that write
         * actually reach" cannot be assumed from the guest's EL -- it has to be
         * printed and read.  That is what caught the bpr==0 assert.
         */
        if (r_crn == 12 || (r_crn == 4 && r_crm == 6)) {
            fprintf(stderr, " [el=%d env_el=%d ns_bank=%d cpsr=0x%x%s]",
                    el, arm_current_el(env),
                    !arm_is_secure_below_el3(env),
                    env->uncached_cpsr,
                    is_write ? "" : "");
            if (is_write) {
                fprintf(stderr, " [value=0x%" PRIx64 "]", value);
            }
        }
        /*
         * Compare the deadline against QEMU's clock -- but ONLY on a CVAL
         * write, where `value` really is an absolute deadline in the guest's
         * counter domain.
         *
         * This block used to fire for every CRn 14 access, which produced two
         * lines that read like evidence and were not:
         *
         *   - on a CTL write, `value` is the control word (1/5/7), so any
         *     positive clock printed "DEADLINE ALREADY PASSED";
         *   - on a read, hv_engine_sysreg_pending() leaves `value` at 0, so it
         *     printed the same thing regardless of what the guest got.
         *
         * Both were misinterpreted once during SMP bring-up.  A trace line has
         * to mean exactly one thing or it is worse than no line at all.
         */
        if (is_write && r_crn == 14 && (r_crm == 2 || r_crm == 3) &&
            r_op2 == 2) {
            uint64_t f = hv_engine_timer_freq(henge_accel_machine());
            uint64_t now = f ? muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                                        f, NANOSECONDS_PER_SECOND) : 0;
            fprintf(stderr, "  [deadline=%" PRIu64 ", qemu_virt_ticks=%" PRIu64
                    ", delta=%" PRId64 " ticks, %s]",
                    value, now, (int64_t)(value - now),
                    now < value ? "future" : "ALREADY PASSED");
        }
        fprintf(stderr, "\n");
    }
}

/* ------------------------------------------------------------------ */
/* The tick source                                                     */
/* ------------------------------------------------------------------ */

/*
 * How long until this vCPU's next generic-timer expiry, in 24 MHz host ticks.
 *
 * The engine asked for none of this before: m->tick was NULL, so every WFI
 * unwound the run and the vCPU was parked until QEMU kicked it.  The engine now
 * gets a deadline it can sleep to.
 *
 * Read from QEMU's own timer state, not the engine's.  That is not a
 * preference: sysreg_external routes CNTV_CVAL/CTL to the cpreg table, so the
 * engine's cntv_cval/cntv_ctl are written once at reset and never again.  The
 * authority is env->cp15.c14_timer[GTIMER_VIRT], which gt_cval_write() fills and
 * gt_recalc_timer() arms.
 *
 * The two timers are merged the way the standalone board merges them (take the
 * earlier of the two), and only enabled-and-not-masked timers count -- bit 0 of
 * CTL is ENABLE, bit 1 is IMASK, and IMASK means the output is suppressed but
 * the compare still happens.
 *
 * Units, and why it is a delta: the guest counts at CNTFRQ (62.5 MHz on -M virt)
 * while the engine sleeps in its own 24 MHz domain.  A difference between two
 * guest-domain values cancels the epoch that QEMU recalibrates on every
 * stop/cont; converting an absolute value would have to reconstruct it.
 */
uint64_t henge_tick_delta24(void *opaque, uint32_t index)
{
    CPUState *cs = qemu_get_cpu(index);
    CPUARMState *env;
    uint64_t freq, now_ns, now_guest, best = 0;
    int t;

    if (!cs) {
        return 0;
    }
    env = &ARM_CPU(cs)->env;
    freq = ARM_CPU(cs)->gt_cntfrq_hz;
    if (!freq) {
        return 0;
    }

    now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    now_guest = muldiv64(now_ns, freq, NANOSECONDS_PER_SECOND);

    for (t = 0; t < 2; t++) {
        int idx = t == 0 ? GTIMER_VIRT : GTIMER_PHYS;
        uint64_t ctl = env->cp15.c14_timer[idx].ctl;
        uint64_t cval = env->cp15.c14_timer[idx].cval;
        uint64_t delta;

        if (!(ctl & 1) || (ctl & 2)) {
            continue;                       /* not enabled, or masked */
        }
        delta = cval - now_guest;           /* unsigned: wraps "already past" */
        if ((int64_t)delta <= 0) {
            return 0;                       /* expired: fire, do not sleep */
        }
        if (!best || delta < best) {
            best = delta;
        }
    }
    if (!best) {
        return 0;
    }
    /* Guest ticks -> 24 MHz host ticks.  Round up: sleeping one tick short of
     * the deadline means waking for nothing, which is the thing this exists to
     * avoid. */
    best = muldiv64(best, 24000000ull, freq);
    return best ? best : 1;
}

/*
 * PSCI, dispatched straight into QEMU's conduit.
 *
 * The tempting route was to widen `if (tcg_enabled() && arm_is_psci_call(...))`
 * in arm_cpu_do_interrupt() and let QEMU's exception machinery deliver the
 * call.  That route drags in the whole TCG exception path -- vector selection,
 * PSTATE updates, syndrome construction -- and then requires translating its
 * result back into the engine's state.  Calling arm_handle_psci_call() directly
 * is both smaller and more honest about what is happening: PSCI is not an
 * exception here, it is a hypercall QEMU has promised to answer.
 *
 * psci.c has no TCG dependency at all (two functions, CPUState and env only),
 * so this is safe in a non-TCG accelerator -- but arm_is_psci_call() *is*
 * compiled out to `return false` when CONFIG_TCG is off, which would turn every
 * HVC into "not PSCI" and then into an UNDEF.  That is a build-time fact, so it
 * is a build-time error rather than a runtime surprise.
 *
 * Register contract: a full sync in, a full sync out.  arm_handle_psci_call()
 * reads env->xregs[0..3] and writes env->xregs[0], and CPU_ON calls
 * arm_set_cpu_on() which resets the *target* CPU through QEMU's own path (which
 * in turn calls our synchronize_post_reset).  PSCI runs a few dozen times during
 * boot, so paying a full TLB flush per call to keep the contract simple is the
 * right trade.
 */
/*
 * Returns true if the exit was one of the seams and has been serviced, in which
 * case the caller should call hv_run() again instead of treating it as a reason
 * to leave the vCPU thread.
 */
bool henge_service_external_exit(CPUState *cs, HvCpu *cpu, int r)
{
    switch (r) {
    case HENGE_EXIT_SYSREG_EXT:
        henge_service_sysreg(cs, cpu);
        return true;
    default:
        return false;
    }
}

/* HENGE_COST: seam 内部两段的累计 + 类别表。 */
void henge_seam_dump(void);
void henge_seam_dump(void)
{
    if (!getenv("HENGE_COST") && !getenv("HENGE_IAR_LAT")) {
        return;
    }
    hv_gicv3_iar_lat_dump();
    fprintf(stderr, "henge-seam: lookup=%llums fn=%llums\n",
            (unsigned long long)(henge_seam_lookup_ns / 1000000),
            (unsigned long long)(henge_seam_fn_ns / 1000000));
    for (int i = 0; i < 4; i++)
        if (henge_cntv_sub_n[i])
            fprintf(stderr, "  cntv[%s] n=%llu avg=%lluns total=%llums\n",
                    i == 0 ? "tval" : i == 1 ? "ctl" : i == 2 ? "cval" : "cntvct",
                    (unsigned long long)henge_cntv_sub_n[i],
                    (unsigned long long)(henge_cntv_sub_ns[i] / henge_cntv_sub_n[i]),
                    (unsigned long long)(henge_cntv_sub_ns[i] / 1000000));
    for (int i = 0; i < 8; i++) {
        if (henge_seam_class_n[i]) {
            fprintf(stderr, "  seam %-6s n=%llu avg=%lluns total=%llums\n",
                    henge_seam_class_name[i],
                    (unsigned long long)henge_seam_class_n[i],
                    (unsigned long long)(henge_seam_class_ns[i] / henge_seam_class_n[i]),
                    (unsigned long long)(henge_seam_class_ns[i] / 1000000));
        }
    }
}
