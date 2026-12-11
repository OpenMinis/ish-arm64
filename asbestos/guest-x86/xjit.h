#ifndef ASBESTOS_X86_XJIT_H
#define ASBESTOS_X86_XJIT_H

// Gadget-template JIT for the x86 guest on x86_64 hosts (-Djit=true, ISH_XJIT).
//
// The x86_64 gadgets keep the guest registers in host registers, so a block's
// gadget stream is already "native code with a dispatch after each gadget".
// For every run of gadgets in a block this splices copies of the gadgets'
// code (built a second time as templates, see ISH_GADGET_TEMPLATES in
// gadgets-x86_64/gadgets.h) into one piece of host code and points the run's
// first stream slot at it. The copies execute the same instructions as the
// gadgets -- same lazy flags, same TLB and fault paths, same reads of their
// arguments from the stream -- minus the indirect jump between gadgets.
// Everything else (chaining, ret_cache, interrupts) is the gadget engine's.
//
// ISH_XJIT=0 turns it off at run time; ISH_XJIT_STATS=1 prints counters when
// the guest's init exits.

#ifdef ISH_XJIT

struct fiber_block;

#ifdef GUEST_X86_64
// The x86_64 guest is translated instruction by instruction (guest-x86_64/
// xlat.c): fiber_block_compile() reports each instruction's gadget range
// around gen_step(), and the stream's final size before gen_end().
struct gen_state;
struct tlb;
void xjit_insn_begin(struct gen_state *state);
void xjit_insn_end(struct gen_state *state, struct tlb *tlb);
void xjit_insns_done(struct gen_state *state);
// INT_XJIT_PROMOTE: translate block now. tmp is the same block compiled
// again just before (so the instruction log is fresh), skip[] its slots that
// differ by design (jump slots, the block pointer slot).
void xjit_promote(struct fiber_block *block, struct fiber_block *tmp, const unsigned *skip, int nskip);
// The run loop saw its thread poked: work the translator left for then.
struct asbestos;
void xjit_poked(struct asbestos *asbestos);
// The run loop's tick (every 1024 blocks).
void xjit_tick(struct asbestos *asbestos);
// A guest process exited (not init).
void xjit_process_exited(void);
#endif

// After gen_end(), before the block is published.
void xjit_block(struct fiber_block *block);
// Chaining made jump_ip[i] of from point at to: let from's native exit
// jump straight into to's translation. Unlink undoes it.
void xjit_link(struct fiber_block *from, int i, struct fiber_block *to);
void xjit_unlink(struct fiber_block *from, int i);
// The block is being freed (no thread runs it).
void xjit_block_free(struct fiber_block *block);
void xjit_dump_stats(void);
// [MinisApp FIX-261211-06] Gives the pages of the code and data regions
// that hold no translation back to the system (they read as zero when
// handed out again). For an embedder whose guest has gone idle; returns
// the bytes released. Not on Windows.
size_t xjit_trim(void);

#endif
#endif
