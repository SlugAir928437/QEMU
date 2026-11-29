#ifndef HENGEVM_DISPATCH_H
#define HENGEVM_DISPATCH_H

#include "cpu.h"
#include "machine.h"

/* Runs translated code until the CPU halts, the test stop PC is reached, or
   something the dispatcher cannot handle happens. Returns the HV_EXIT_* reason. */
int hv_run(HvCpu *cpu);
/* Runs a single block (after interrupt checks). */
int hv_run_one(HvCpu *cpu);

/* Drops every translated block (the JIT region is reused from the start). */
void hv_flush_blocks(HvMachine *m);

void hv_enter(HvCpu *cpu, void *block);
/* While hv_run runs, the host FPCR/FPSR hold the guest's; these move them in and out. */
void hv_fp_enter(HvCpu *cpu);
void hv_fp_leave(HvCpu *cpu);

void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what);

/* ---- interrupt chain trace (HV_IRQTRACE=1) --------------------------------
   Per-iteration paired record.  Every event carries (seq, cpu, kind, pc, daif,
   line, aux); seq is global so two CPUs' chains can be merged and ordered.
   Ring only -- output happens on a storm threshold or hv_irqtrace_dump().
   Kinds 1..3 cover WFI, 4 the unmask that follows an MSR DAIF, 5 the delivery
   decision (aux=1 delivered, 0 declined), 6/7 the IAR read, 8 the EOIR write. */
enum {
    HV_IT_WFI_HIGH = 1,
    HV_IT_WFI_SLEEP,
    HV_IT_WFI_BAIL,
    HV_IT_UNMASK,
    HV_IT_DECIDE,
    HV_IT_IAR,
    HV_IT_EOIR,
};

void hv_irqtrace(HvCpu *cpu, int kind, uint64_t pc, uint64_t daif, int line, int aux);
void hv_irqtrace_dump(int cpu_index);

#endif
