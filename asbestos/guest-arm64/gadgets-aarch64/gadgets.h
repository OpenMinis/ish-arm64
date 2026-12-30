#include "../../gadgets-generic.h"
#include "cpu-offsets.h"
#include "util/macopt.h"

// Count one chained block transition; to `out` every 1024 of them, where the
// run loop looks at the timer, pokes and page table changes. Clobbers \tmp.
//
// With no native code around, the count lives in host register w27, set by
// fiber_enter and written back by fiber_exit. Native code (jit.c, AOT images)
// has a pinned guest register in x27 and leaves it there when it goes on with
// a gadget block, so with ISH_JIT the count stays in cpu->cycle, which native
// code counts in too: a w27 left at a guest's 0 took 2^32 blocks to run out,
// and until then the thread saw no signal and let no munmap through. jit_abi()
// cannot tell, and an image recorded earlier cannot be given another register.
.macro count_block out, tmp
#ifdef ISH_JIT
    ldr \tmp, [_cpu, #CPU_cycle]
    add \tmp, \tmp, #1
    str \tmp, [_cpu, #CPU_cycle]
    tst \tmp, #0x3ff
#else
    subs w27, w27, #1
#endif
    b.eq \out
.endm

// === DEBUG ISOLATION SWITCHES ===
// Uncomment to disable specific JIT optimizations for debugging:
// #define DISABLE_RET_CACHE       1    // RET always returns to main loop
// #define DISABLE_BLOCK_CHAINING  1    // All branches return to main loop
// #define ENABLE_HIGHBIT_CHECK    1    // Check for dirty bits 32-63 after each insn
// #define ENABLE_WRITE_WATCHPOINT  1    // Check every store against watched pages (arm via ISH_WATCH_PAGE/ISH_WATCH_PAGE2; ~4 insns per store when compiled in)
// =================================

// Interrupt types (from emu/interrupt.h)
#define INT_NONE -1
#define INT_DIV 0
#define INT_DEBUG 1
#define INT_NMI 2
#define INT_BREAKPOINT 3
#define INT_OVERFLOW 4
#define INT_BOUND 5
#define INT_UNDEFINED 6
#define INT_FPU 7
#define INT_DOUBLE 8
#define INT_GPF 13
#define INT_TIMER 32
#define INT_SYSCALL 0x80

/*
 * ARM64-on-ARM64 Register Mapping
 *
 * When running ARM64 guest code on an ARM64 host, we can use a near-direct
 * mapping of registers. However, we still need to reserve some registers
 * for internal use:
 *
 * Host registers:
 *   x0-x7    - Scratch / function arguments
 *   x8       - Indirect result location (scratch for us)
 *   x9-x15   - Caller-saved temporaries
 *   x16-x17  - IP0/IP1, linker scratch
 *   x18      - Platform register (reserved on some platforms)
 *   x19-x28  - Callee-saved (we use these for guest state)
 *   x29      - Frame pointer
 *   x30      - Link register
 *   sp       - Stack pointer
 *
 * Guest register mapping:
 *   Since we need to preserve guest x0-x30 plus SP and PC, we use
 *   a combination of in-memory storage and cached hot registers.
 */

// CPU state pointer (always in x1 for consistency with x86 guest)
_cpu    .req x1
_tlb    .req x2

// Current instruction pointer (guest PC)
_pc     .req x28

// Temporary registers for gadget use
_tmp    .req x0
_tmp2   .req x8
_addr   .req x7    // Changed from x3/x4 to x7 to avoid conflict with guest low registers

// For compatibility, we use memory-based access for most guest registers
// Only a few hot registers are cached in host registers

.extern fiber_exit

// a base register of 31 is SP: gadgets load it as regs[31]
.if CPU_sp - CPU_x0 - 31 * 8
.error "SP does not follow x30 in struct cpu_state"
.endif

.macro .gadget name
    .global NAME(gadget_\()\name)
    .align 4
    NAME(gadget_\()\name) :
.endm

.macro gret pop=0
.if \pop == 0
    ldr x8, [_pc], #8
.else
    ldr x8, [_pc, \pop*8]!
    add _pc, _pc, 8
.endif
#ifdef ISH_GADGET_PROFILE
    // Profile: append next-gadget pointer to a ring buffer indexed by g_profile_idx.
    // Single-threaded JIT path, no atomic needed. Caller must ensure x9-x12 free
    // (gret runs in callee-saved frame state at gadget boundary).
    adrp x9, NAME(g_profile_idx)@PAGE
    ldr  x10, [x9, NAME(g_profile_idx)@PAGEOFF]
    adrp x11, NAME(g_profile_buf)@PAGE
    add  x11, x11, NAME(g_profile_buf)@PAGEOFF
    and  x12, x10, #0xffff           // ring index = idx & 65535
    str  x8, [x11, x12, lsl #3]
    add  x10, x10, #1
    str  x10, [x9, NAME(g_profile_idx)@PAGEOFF]
#endif
    br x8
.endm

/*
 * Memory Access Helpers
 *
 * These macros handle TLB lookups and memory access for the guest.
 */
.irp type, read,write

.macro \type\()_prep size, id
#ifdef ENABLE_WRITE_WATCHPOINT
    .ifc \type,write
    // Write watchpoint: compare guest page against watched page
    // x7 = guest address at this point (before TLB translation)
    // g_watch_page_val is loaded from a nearby literal pool
    adrp x8, NAME(g_watch_pages)@PAGE
    add x8, x8, NAME(g_watch_pages)@PAGEOFF
    ldp x8, x9, [x8]                  // watched pages 1 and 2
    cbz x8, 9f                        // skip if no watchpoint set
    and x10, x7, #0xfffffffffffff000  // guest page
    cmp x10, x8
    b.eq watch_hit_\id
    cbz x9, 9f
    cmp x10, x9
    b.eq watch_hit_\id
9:
    .endif
#endif
    // Cross-page check: if page offset > (0x1000 - access_size), need special handling
    and w8, w7, #0xfff
    cmp x8, #(0x1000-(\size/8))
    .ifc \type,read
        b.hi crosspage_load_\id
    .else
        b.hi crosspage_write_prep_\id
    .endif

    // Extract page-aligned address (48-bit address space, clear low 12 bits)
    and x8, x7, #0xfffffffffffff000
    .ifc \type,write
        str x8, [_tlb, #(-TLB_entries+TLB_dirty_page)]
    .endif
    // A stale TLB (another thread changed the mappings, tlb->stale is
    // TLB_STALE) then matches no entry and every access takes the miss path.
    ldr x10, [_tlb, #(-TLB_entries+TLB_stale)]
    orr x8, x8, x10

    // TLB index calculation: (addr >> 12) ^ (addr >> 26) masked to TLB_SIZE-1
    // (TLB_BITS 13), times the size of an entry (32): the index stays at bit 12
    eor x9, x7, x7, lsr #13
    and x9, x9, #0x1fff000
    add x9, _tlb, x9, lsr #7

    .ifc \type,read
        ldr x10, [x9, #TLB_ENTRY_page]
    .else
        ldr x10, [x9, #TLB_ENTRY_page_if_writable]
    .endif

    cmp x8, x10
    b.ne handle_miss_\id

    ldr x10, [x9, #TLB_ENTRY_data_minus_addr]

    // NOTE: segfault_addr is NOT stored here for performance.
    // On JIT crash (stale TLB SIGSEGV), crash_handler reconstructs
    // guest_addr = (x7 - x10) & 0xffffffffffff from ucontext registers.
    add x7, x10, x7                // host_addr = data_minus_addr + guest_addr
back_\id:
.endm

.macro \type\()_bullshit size, id
handle_miss_\id :
    bl NAME(handle_\type\()_miss)
    cbz x0, segfault_\type\()_\id
    mov _addr, x0
    b back_\id
segfault_\type\()_\id :
    ldr x8, [_tlb, #(-TLB_entries+TLB_segfault_addr)]
    str x8, [_cpu, #CPU_segfault_addr]
    .ifc \type,read
        strb wzr, [_cpu, #CPU_segfault_was_write]
    .else
        mov w9, #1
        strb w9, [_cpu, #CPU_segfault_was_write]
    .endif
    // Store current block's guest address as PC for better crash reporting
    // _pc points to current position in code stream
    // Block header (fiber_block) is at _pc - FIBER_BLOCK_code (approximately)
    // But _pc varies, so store LOCAL_value with _pc for debugging
    str _pc, [_cpu, #LOCAL_value]
    mov w0, #INT_GPF
    b fiber_exit
crosspage_load_\id :
    mov x19, #(\size/8)
    bl NAME(crosspage_load)
    b back_\id
.ifc \type,write
crosspage_write_prep_\id :
    str x7, [_cpu, #LOCAL_value_addr]
    add _addr, _cpu, #LOCAL_value
    b back_\id
crosspage_store_\id :
    mov x19, #(\size/8)
    bl NAME(crosspage_store)
    b back_write_done_\id
.endif
#ifdef ENABLE_WRITE_WATCHPOINT
.ifc \type,write
watch_hit_\id :
    // Write watchpoint hit: guest addr in x7 matches watched page
    // Save all state and call C handler
    // x24 = saved guest addr (set by caller before write_prep)
    // _pc = current position in code stream
    stp x19, x20, [sp, #-0x60]!
    stp x21, x22, [sp, #0x10]
    stp x23, x24, [sp, #0x20]
    stp x25, x26, [sp, #0x30]
    stp x27, x28, [sp, #0x40]
    str lr, [sp, #0x50]
    save_c
    mov x0, _cpu               // arg0: cpu_state
    mov x1, x7                 // arg1: guest store address (still in x7)
    mov x2, _pc                // arg2: code stream pointer (for PC recovery)
    bl NAME(jit_watch_write_hit)
    restore_c
    ldr lr, [sp, #0x50]
    ldp x27, x28, [sp, #0x40]
    ldp x25, x26, [sp, #0x30]
    ldp x23, x24, [sp, #0x20]
    ldp x21, x22, [sp, #0x10]
    ldp x19, x20, [sp], #0x60
    // Fall through to the normal write_prep path (re-do the cross-page check)
    and w8, w7, #0xfff
    cmp x8, #(0x1000-(\size/8))
    b.hi crosspage_write_prep_\id
    and x8, x7, #0xfffffffffffff000
    str x8, [_tlb, #(-TLB_entries+TLB_dirty_page)]
    ubfx x9, x7, #12, #13
    eor x9, x9, x7, lsr #25
    and w9, w9, #0x1fff
    lsl x9, x9, #5
    add x9, x9, _tlb
    ldr x10, [x9, #TLB_ENTRY_page_if_writable]
    cmp x8, x10
    b.ne handle_miss_\id
    ldr x10, [x9, #TLB_ENTRY_data_minus_addr]
    add x7, x10, x7
    b back_\id
.endif
#endif
.endm

.endr

.macro write_done size, id
    add x8, _cpu, #LOCAL_value
    cmp x8, x7
    b.eq crosspage_store_\id
back_write_done_\id :
.endm

/*
 * Guest Register Access Macros
 *
 * For ARM64 guest, we access registers directly from the cpu_state structure.
 */
.macro load_guest_reg host_reg, guest_idx
    ldr \host_reg, [_cpu, #(CPU_x0 + \guest_idx * 8)]
.endm

.macro store_guest_reg host_reg, guest_idx
    str \host_reg, [_cpu, #(CPU_x0 + \guest_idx * 8)]
.endm

.macro load_guest_sp host_reg
    ldr \host_reg, [_cpu, #CPU_sp]
.endm

.macro store_guest_sp host_reg
    str \host_reg, [_cpu, #CPU_sp]
.endm

.macro load_guest_pc host_reg
    ldr \host_reg, [_cpu, #CPU_pc]
.endm

.macro store_guest_pc host_reg
    str \host_reg, [_cpu, #CPU_pc]
.endm

/*
 * Flag manipulation
 * Note: These must not use x8-x15 as they might be in use by calling code
 */
.macro load_flags
    ldr w17, [_cpu, #CPU_nzcv]
    msr nzcv, x17
.endm

.macro store_flags
    mrs x17, nzcv
    str w17, [_cpu, #CPU_nzcv]
.endm

/*
 * Context save/restore for calling C functions
 * Must save all caller-saved registers (x0-x18) + LR
 */
.macro save_c
    stp x0, x1, [sp, -0xa0]!
    stp x2, x3, [sp, 0x10]
    stp x4, x5, [sp, 0x20]
    stp x6, x7, [sp, 0x30]
    stp x8, x9, [sp, 0x40]
    stp x10, x11, [sp, 0x50]
    stp x12, x13, [sp, 0x60]
    stp x14, x15, [sp, 0x70]
    stp x16, x17, [sp, 0x80]
    stp x18, lr, [sp, 0x90]
    // Where in the stream this is, if the C code meets a page that is gone
    // (cpu_recover_fault): it has x28 for itself.
    str _pc, [_cpu, #LOCAL_fault_stream]
.endm

.macro restore_c
    ldp x18, lr, [sp, 0x90]
    ldp x16, x17, [sp, 0x80]
    ldp x14, x15, [sp, 0x70]
    ldp x12, x13, [sp, 0x60]
    ldp x10, x11, [sp, 0x50]
    ldp x8, x9, [sp, 0x40]
    ldp x6, x7, [sp, 0x30]
    ldp x4, x5, [sp, 0x20]
    ldp x2, x3, [sp, 0x10]
    ldp x0, x1, [sp], 0xa0
    str xzr, [_cpu, #LOCAL_fault_stream]
.endm

# vim: ft=gas
