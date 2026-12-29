#include "asbestos/asbestos.h"
#include "asbestos/frame.h"
#include "emu/cpu.h"
#include "emu/tlb.h"

void cpu() {
#if defined(GUEST_X86) || !defined(GUEST_ARM64)
    // x86 register offsets
    OFFSET(CPU, cpu_state, eax);
    OFFSET(CPU, cpu_state, ebx);
    OFFSET(CPU, cpu_state, ecx);
    OFFSET(CPU, cpu_state, edx);
    OFFSET(CPU, cpu_state, esi);
    OFFSET(CPU, cpu_state, edi);
    OFFSET(CPU, cpu_state, ebp);
    OFFSET(CPU, cpu_state, esp);
    OFFSET(CPU, cpu_state, ax);
    OFFSET(CPU, cpu_state, bx);
    OFFSET(CPU, cpu_state, cx);
    OFFSET(CPU, cpu_state, dx);
    OFFSET(CPU, cpu_state, si);
    OFFSET(CPU, cpu_state, di);
    OFFSET(CPU, cpu_state, bp);
    OFFSET(CPU, cpu_state, sp);
    OFFSET(CPU, cpu_state, eip);
    OFFSET(CPU, cpu_state, gs);
    OFFSET(CPU, cpu_state, tls_ptr);
#ifdef GUEST_X86_64
    OFFSET(CPU, cpu_state, rip);
    OFFSET(CPU, cpu_state, gs_base);
    OFFSET(CPU, cpu_state, r8);
    OFFSET(CPU, cpu_state, r9);
    OFFSET(CPU, cpu_state, r10);
    OFFSET(CPU, cpu_state, r11);
    OFFSET(CPU, cpu_state, r12);
    OFFSET(CPU, cpu_state, r13);
    OFFSET(CPU, cpu_state, r14);
    OFFSET(CPU, cpu_state, r15);
#endif

    OFFSET(CPU, cpu_state, eflags);
    OFFSET(CPU, cpu_state, of);
    OFFSET(CPU, cpu_state, cf);
    OFFSET(CPU, cpu_state, res);
    OFFSET(CPU, cpu_state, op1);
    OFFSET(CPU, cpu_state, op2);
    OFFSET(CPU, cpu_state, flags_res);
    OFFSET(CPU, cpu_state, df_offset);
    OFFSET(CPU, cpu_state, fsw);
    OFFSET(CPU, cpu_state, xmm);
    MACRO(PF_RES);
    MACRO(ZF_RES);
    MACRO(SF_RES);
    MACRO(AF_OPS);
    MACRO(PF_FLAG);
    MACRO(AF_FLAG);
    MACRO(ZF_FLAG);
    MACRO(SF_FLAG);
    MACRO(DF_FLAG);
#elif defined(GUEST_ARM64)
    // ARM64 register offsets
    OFFSET(CPU, cpu_state, x0);
    OFFSET(CPU, cpu_state, x1);
    OFFSET(CPU, cpu_state, x2);
    OFFSET(CPU, cpu_state, x3);
    OFFSET(CPU, cpu_state, x4);
    OFFSET(CPU, cpu_state, x5);
    OFFSET(CPU, cpu_state, x6);
    OFFSET(CPU, cpu_state, x7);
    OFFSET(CPU, cpu_state, x8);
    OFFSET(CPU, cpu_state, x9);
    OFFSET(CPU, cpu_state, x10);
    OFFSET(CPU, cpu_state, x11);
    OFFSET(CPU, cpu_state, x12);
    OFFSET(CPU, cpu_state, x13);
    OFFSET(CPU, cpu_state, x14);
    OFFSET(CPU, cpu_state, x15);
    OFFSET(CPU, cpu_state, x16);
    OFFSET(CPU, cpu_state, x17);
    OFFSET(CPU, cpu_state, x18);
    OFFSET(CPU, cpu_state, x19);
    OFFSET(CPU, cpu_state, x20);
    OFFSET(CPU, cpu_state, x21);
    OFFSET(CPU, cpu_state, x22);
    OFFSET(CPU, cpu_state, x23);
    OFFSET(CPU, cpu_state, x24);
    OFFSET(CPU, cpu_state, x25);
    OFFSET(CPU, cpu_state, x26);
    OFFSET(CPU, cpu_state, x27);
    OFFSET(CPU, cpu_state, x28);
    OFFSET(CPU, cpu_state, x29);
    OFFSET(CPU, cpu_state, x30);
    OFFSET(CPU, cpu_state, sp);
    OFFSET(CPU, cpu_state, pc);
    OFFSET(CPU, cpu_state, tls_ptr);

    // ARM64 flags (NZCV)
    OFFSET(CPU, cpu_state, nf);
    OFFSET(CPU, cpu_state, zf);
    OFFSET(CPU, cpu_state, cf);
    OFFSET(CPU, cpu_state, vf);
    OFFSET(CPU, cpu_state, nzcv);

    // FP registers
    OFFSET(CPU, cpu_state, fp);
    OFFSET(CPU, cpu_state, fpcr);
    OFFSET(CPU, cpu_state, fpsr);

    // Exclusive monitor
    OFFSET(CPU, cpu_state, excl_addr);
    OFFSET(CPU, cpu_state, excl_val);
    OFFSET(CPU, cpu_state, excl_val2);

    // Cycle counter (for timer interrupts in chained blocks)
    OFFSET(CPU, cpu_state, cycle);
    OFFSET(CPU, cpu_state, poll_page);
#endif

    // Common offsets
    OFFSET(LOCAL, fiber_frame, bp);
    OFFSET(LOCAL, fiber_frame, value);
    OFFSET(LOCAL, fiber_frame, value_addr);
    OFFSET(LOCAL, fiber_frame, last_block);
    OFFSET(LOCAL, fiber_frame, jit_exit_sp);
    OFFSET(LOCAL, fiber_frame, fault_stream);
    OFFSET(LOCAL, fiber_frame, ret_cache);
    OFFSET(CPU, cpu_state, segfault_addr);
    OFFSET(CPU, cpu_state, segfault_was_write);
    OFFSET(CPU, cpu_state, poked_ptr);
    OFFSET(CPU, cpu_state, _poked);
    OFFSET(CPU, cpu_state, cycle);
    MACRO(MEM_READ);
    MACRO(MEM_WRITE);

    OFFSET(FIBER_BLOCK, fiber_block, addr);
    OFFSET(FIBER_BLOCK, fiber_block, code);
#ifdef ISH_JIT
    OFFSET(FIBER_BLOCK, fiber_block, jit_pending);
    OFFSET(FIBER_BLOCK, fiber_block, jit_heat);
#endif

    OFFSET(TLB, tlb, entries);
    OFFSET(TLB, tlb, mmu);
    OFFSET(TLB, tlb, dirty_page);
    OFFSET(TLB, tlb, segfault_addr);
#ifdef GUEST_64BIT
    OFFSET(TLB, tlb, stale);
#endif
    OFFSET(TLB, tlb, block_cache);      // inline indirect-branch target cache
    OFFSET(TLB, tlb, block_cache_gen);
    OFFSET(MMU, mmu, asbestos);
#ifndef ENGINE_DYNARMIC
    OFFSET(ASBESTOS, asbestos, invalidate_gen);
#endif
    MACRO(TLB_BITS);
    OFFSET(TLB_ENTRY, tlb_entry, page);
    OFFSET(TLB_ENTRY, tlb_entry, page_if_writable);
    OFFSET(TLB_ENTRY, tlb_entry, data_minus_addr);
#ifdef GUEST_64BIT
    OFFSET(TLB_ENTRY, tlb_entry, gen);
    OFFSET(MMU, mmu, changes);
#endif
}
