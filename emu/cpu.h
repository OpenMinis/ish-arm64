#ifndef EMU_CPU_H
#define EMU_CPU_H

#include "misc.h"
#include "emu/mmu.h"

#ifdef __KERNEL__
#include <linux/stddef.h>
#else
#include <stddef.h>
#endif

// Include architecture-specific CPU state definition
#if defined(GUEST_X86)
#include "emu/arch/x86/cpu.h"
#elif defined(GUEST_ARM64)
#include "emu/arch/arm64/cpu.h"
#else
// Default to x86 for backward compatibility
#include "emu/arch/x86/cpu.h"
#endif

// Common CPU interface
struct cpu_state;
struct tlb;
int cpu_run_to_interrupt(struct cpu_state *cpu, struct tlb *tlb);
// Count this thread in as running guest code before taking the address
// space's lock, and out after letting go of it (the JIT code region's flush
// waits for everyone out; asbestos/asbestos.c). cpu_run_to_interrupt() does
// it itself when the caller didn't.
void cpu_world_enter(void);
void cpu_world_leave(void);
void cpu_poke(struct cpu_state *cpu);
// The task's poll page for the arm64 JIT (cpu_state.poll_page): one of its own
// when it is made (after the copy from its parent), given back when it goes.
void cpu_poll_init(struct cpu_state *cpu);
void cpu_poll_release(struct cpu_state *cpu);

#define CPU_OFFSET(field) offsetof(struct cpu_state, field)

#endif
