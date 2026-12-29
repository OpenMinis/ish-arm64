#include "dynarmic/dyn.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>

#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "util/cas16.h"

namespace A64 = Dynarmic::A64;
using Dynarmic::HaltReason;
using A64::VAddr;
using A64::Vector;

struct dyn_cpu final : A64::UserCallbacks {
    dyn_host host;
    void *owner = nullptr;
    dyn_entry *table = nullptr;
    std::uint64_t tpidr = 0;
    const std::uint64_t tpidrro = 0;
    std::uint64_t ticks_left = 0;
    dyn_stop stop{};
    std::uint64_t fetches = 0;  // guest instructions read to be translated
    // The reservation is this thread's own: what decides whether a store-exclusive succeeds is the host
    // compare-exchange with the value that was loaded (as in ish's other engine).
    Dynarmic::ExclusiveMonitor monitor{1};
    std::unique_ptr<A64::Jit> jit;

    explicit dyn_cpu(const dyn_host &h) : host(h) {
        A64::UserConfig conf{};
        conf.callbacks = this;
        conf.global_monitor = &monitor;
        conf.tpidr_el0 = &tpidr;
        conf.tpidrro_el0 = &tpidrro;
        conf.cntfrq_el0 = 1000000000;
        conf.wall_clock_cntpct = true;
        conf.page_table = reinterpret_cast<void **>(&table);
        conf.page_table_rw_pairs = true;
        conf.page_table_address_space_bits = DYN_TABLE_BITS;
        conf.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        conf.only_detect_misalignment_via_page_table_on_page_boundary = true;
        conf.check_halt_on_memory_access = true;
        conf.code_cache_size = 256 * 1024 * 1024;  // address space, used as it fills
        if (const char *e = std::getenv("ISH_DYN_NOOPT"); e && *e == '1')
            conf.optimizations = Dynarmic::no_optimizations;
        jit = std::make_unique<A64::Jit>(conf);
    }

    void Stop(dyn_reason reason, std::uint64_t addr = 0, bool write = false) {
        if (stop.reason != DYN_QUANTUM)
            return;  // the first one counts
        stop = {reason, addr, write};
        jit->HaltExecution(reason == DYN_FAULT || reason == DYN_MISALIGNED ? HaltReason::MemoryAbort : HaltReason::UserDefined1);
    }

    // The guest's memory is touched here. The page can be gone although it is mapped (a file that was cut),
    // and then the host's signal handler lets this thread go on in dyn_touch_failed(). False: that happened.
    template<typename F>
    static bool Touch(F f) {
#ifdef _WIN32       // no file can be cut there while it is mapped
        f();
        return true;
#else
        jump back;
        if (__builtin_setjmp(back) != 0)
            return false;
        touching = &back;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        f();
        std::atomic_signal_fence(std::memory_order_seq_cst);
        touching = nullptr;
        return true;
#endif
    }
    using jump = void *[5];     // the compiler's own: cheaper than the library's
    static inline thread_local jump *volatile touching = nullptr;

    // The top byte of a data address is ignored (TBI, on for every Linux process).
    static std::uint64_t Untag(VAddr a) { return a & 0x00ffffffffffffff; }
    static constexpr std::uint64_t kPage = 4096;

    bool Copy(VAddr vaddr, void *data, std::size_t size, bool write) {
        std::uint64_t a = Untag(vaddr);
        auto *d = static_cast<char *>(data);
        while (size != 0) {
            const std::uint64_t off = a & (kPage - 1);
            const std::size_t n = std::min<std::uint64_t>(size, kPage - off);
            auto *p = static_cast<char *>(host.translate(owner, a - off, write));
            if (p == nullptr || !Touch([=] { write ? std::memcpy(p + off, d, n) : std::memcpy(d, p + off, n); })) {
                Stop(DYN_FAULT, a, write);
                return false;
            }
            a += n;
            d += n;
            size -= n;
        }
        return true;
    }
    template<typename T>
    T Read(VAddr a) {
        T v{};
        if ((a & (kPage - 1)) + sizeof(T) <= kPage) {
            const std::uint64_t u = Untag(a);
            auto *p = static_cast<char *>(host.translate(owner, u & ~(kPage - 1), false));
            if (p == nullptr || !Touch([&] { std::memcpy(&v, p + (u & (kPage - 1)), sizeof(T)); }))   // one mov: single-copy atomic
                Stop(DYN_FAULT, u, false);
            return v;
        }
        Copy(a, &v, sizeof(T), false);
        return v;
    }
    template<typename T>
    void Write(VAddr a, T v) {
        if ((a & (kPage - 1)) + sizeof(T) <= kPage) {
            const std::uint64_t u = Untag(a);
            auto *p = static_cast<char *>(host.translate(owner, u & ~(kPage - 1), true));
            if (p == nullptr || !Touch([&] { std::memcpy(p + (u & (kPage - 1)), &v, sizeof(T)); }))
                Stop(DYN_FAULT, u, true);
            return;
        }
        // Both pages have to be there before either is written.
        const std::uint64_t second = (Untag(a) + sizeof(T) - 1) & ~(kPage - 1);
        if (host.translate(owner, second, true) == nullptr) {
            if (host.translate(owner, Untag(a) & ~(kPage - 1), true) == nullptr)
                Stop(DYN_FAULT, Untag(a), true);
            else
                Stop(DYN_FAULT, second, true);
            return;
        }
        Copy(a, &v, sizeof(T), true);
    }
    template<typename T>
    static bool CompareExchange(T *at, T *expected, T desired) {
        return __atomic_compare_exchange_n(at, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    static bool CompareExchange(unsigned __int128 *at, unsigned __int128 *expected, unsigned __int128 desired) { return cas16(at, expected, desired); }
    template<typename T>
    A64::AtomicCompareExchangeResult Exchange(VAddr a, void *expected, const void *desired) {
        const std::uint64_t u = Untag(a);
        // Within 16 bytes these work, as on processors with FEAT_LSE2. (The host's work everywhere.)
        if ((u & 15) + sizeof(T) > 16) {
            Stop(DYN_MISALIGNED, u, true);
            return A64::AtomicCompareExchangeResult::Abort;
        }
        auto *p = static_cast<char *>(host.translate(owner, u & ~(kPage - 1), true));
        if (p == nullptr) {
            Stop(DYN_FAULT, u, true);
            return A64::AtomicCompareExchangeResult::Abort;
        }
        T e, d;
        std::memcpy(&e, expected, sizeof(T));
        std::memcpy(&d, desired, sizeof(T));
        bool ok = false;
        if (!Touch([&] { ok = CompareExchange(reinterpret_cast<T *>(p + (u & (kPage - 1))), &e, d); })) {
            Stop(DYN_FAULT, u, true);
            return A64::AtomicCompareExchangeResult::Abort;
        }
        std::memcpy(expected, &e, sizeof(T));
        return ok ? A64::AtomicCompareExchangeResult::Exchanged : A64::AtomicCompareExchangeResult::Mismatch;
    }

    std::optional<std::uint32_t> MemoryReadCode(VAddr a) override {
        if (a & 3)      // no instruction begins there, and it might reach into the next page
            return std::nullopt;
        host.code_page(owner, a & ~(kPage - 1));
        fetches++;
        auto *p = (a >> 48) != 0 ? nullptr : static_cast<char *>(host.translate(owner, a & ~(kPage - 1), false));
        if (p == nullptr)
            return std::nullopt;
        std::uint32_t v;
        if (!Touch([&] { std::memcpy(&v, p + (a & (kPage - 1)), 4); }))
            return std::nullopt;
        return v;
    }
    std::uint8_t MemoryRead8(VAddr a) override { return Read<std::uint8_t>(a); }
    std::uint16_t MemoryRead16(VAddr a) override { return Read<std::uint16_t>(a); }
    std::uint32_t MemoryRead32(VAddr a) override { return Read<std::uint32_t>(a); }
    std::uint64_t MemoryRead64(VAddr a) override { return Read<std::uint64_t>(a); }
    Vector MemoryRead128(VAddr a) override { return Read<Vector>(a); }
    void MemoryWrite8(VAddr a, std::uint8_t v) override { Write(a, v); }
    void MemoryWrite16(VAddr a, std::uint16_t v) override { Write(a, v); }
    void MemoryWrite32(VAddr a, std::uint32_t v) override { Write(a, v); }
    void MemoryWrite64(VAddr a, std::uint64_t v) override { Write(a, v); }
    void MemoryWrite128(VAddr a, Vector v) override { Write(a, v); }

    template<typename T, typename V>
    bool Store(VAddr a, V v, V e) {
        return Exchange<T>(a, &e, &v) == A64::AtomicCompareExchangeResult::Exchanged;
    }
    bool MemoryWriteExclusive8(VAddr a, std::uint8_t v, std::uint8_t e) override { return Store<std::uint8_t>(a, v, e); }
    bool MemoryWriteExclusive16(VAddr a, std::uint16_t v, std::uint16_t e) override { return Store<std::uint16_t>(a, v, e); }
    bool MemoryWriteExclusive32(VAddr a, std::uint32_t v, std::uint32_t e) override { return Store<std::uint32_t>(a, v, e); }
    bool MemoryWriteExclusive64(VAddr a, std::uint64_t v, std::uint64_t e) override { return Store<std::uint64_t>(a, v, e); }
    bool MemoryWriteExclusive128(VAddr a, Vector v, Vector e) override { return Store<unsigned __int128>(a, v, e); }
    A64::AtomicCompareExchangeResult MemoryAtomicCompareExchange(VAddr a, std::size_t size, void *e, const void *d) override {
        switch (size) {
        case 1: return Exchange<std::uint8_t>(a, e, d);
        case 2: return Exchange<std::uint16_t>(a, e, d);
        case 4: return Exchange<std::uint32_t>(a, e, d);
        case 8: return Exchange<std::uint64_t>(a, e, d);
        default: return Exchange<unsigned __int128>(a, e, d);
        }
    }

    // What dynarmic does not translate. Few of these run in practice: system registers, mostly.
    bool Emulate(std::uint32_t insn) {
        const unsigned rt = insn & 31;
        auto set = [&](std::uint64_t v) { if (rt != 31) jit->SetRegister(rt, v); };
        if ((insn & 0xffffffe0) == 0xd51b4220)      // msr daif: Go's runtime
            return true;
        uint64_t value;
        if ((insn & 0xfff00000) != 0xd5300000 || !guest_arm64_id_register((insn >> 5) & 0x7fff, &value))
            return false;
        set(value);                                 // mrs of an ID register, as Linux answers it
        return true;
    }
    void InterpreterFallback(VAddr pc, std::size_t count) override {
        for (; count != 0; count--, pc += 4) {
            const auto insn = MemoryReadCode(pc);
            if (!insn) {
                jit->SetPC(pc);
                return Stop(DYN_FETCH_FAULT, pc);
            }
            if (!Emulate(*insn)) {
                static const bool trace = std::getenv("ISH_DYN_TRACE") != nullptr;
                if (trace)
                    std::fprintf(stderr, "[dynarmic] not translated: %08x at %llx\n", *insn, (unsigned long long) pc);
                jit->SetPC(pc);
                return Stop(DYN_UNDEFINED);
            }
            jit->SetPC(pc + 4);
        }
    }
    void CallSVC(std::uint32_t) override { Stop(DYN_SVC); }
    void ExceptionRaised(VAddr pc, A64::Exception exception) override {
        switch (exception) {
        case A64::Exception::NoExecuteFault: Stop(DYN_FETCH_FAULT, pc); break;
        case A64::Exception::Breakpoint: Stop(DYN_BREAKPOINT, pc); break;
        case A64::Exception::UnallocatedEncoding:
        case A64::Exception::ReservedValue:
        case A64::Exception::UnpredictableInstruction: Stop(DYN_UNDEFINED, pc); break;
        default: break;     // hints
        }
    }
    void InstructionCacheOperationRaised(A64::InstructionCacheOperation, VAddr a) override { host.code_changed(owner, Untag(a)); }

    void AddTicks(std::uint64_t ticks) override { ticks_left -= std::min(ticks, ticks_left); }
    std::uint64_t GetTicksRemaining() override { return ticks_left; }
    std::uint64_t GetCNTPCT() override {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return std::uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
    }
};

extern "C" {
struct dyn_cpu *dyn_new(const struct dyn_host *host) { return new dyn_cpu(*host); }
void dyn_free(struct dyn_cpu *cpu) { delete cpu; }

void dyn_bind(struct dyn_cpu *cpu, void *owner, dyn_entry *table) {
    cpu->owner = owner;
    cpu->table = table;
    cpu->jit->ClearExclusiveState();
}

void dyn_load(struct dyn_cpu *cpu, const struct dyn_regs *r) {
    std::array<std::uint64_t, 31> x;
    std::memcpy(x.data(), r->x, sizeof(x));
    cpu->jit->SetRegisters(x);
    std::array<Vector, 32> v;
    std::memcpy(v.data(), r->v, sizeof(v));
    cpu->jit->SetVectors(v);
    cpu->jit->SetSP(*r->sp);
    cpu->jit->SetPC(*r->pc);
    cpu->jit->SetPstate(*r->nzcv);
    cpu->jit->SetFpcr(*r->fpcr);
    cpu->jit->SetFpsr(*r->fpsr);
    cpu->tpidr = *r->tls;
}

void dyn_store(struct dyn_cpu *cpu, const struct dyn_regs *r) {
    const auto x = cpu->jit->GetRegisters();
    std::memcpy(r->x, x.data(), sizeof(x));
    const auto v = cpu->jit->GetVectors();
    std::memcpy(r->v, v.data(), sizeof(v));
    *r->sp = cpu->jit->GetSP();
    *r->pc = cpu->jit->GetPC();
    *r->nzcv = cpu->jit->GetPstate();
    *r->fpcr = cpu->jit->GetFpcr();
    *r->fpsr = cpu->jit->GetFpsr();
    *r->tls = cpu->tpidr;
}

uint64_t dyn_fetches(const struct dyn_cpu *cpu) { return cpu->fetches; }
void dyn_clear_exclusive(struct dyn_cpu *cpu) { cpu->jit->ClearExclusiveState(); }

void dyn_run(struct dyn_cpu *cpu, uint64_t ticks, struct dyn_stop *stop) {
    cpu->stop = {DYN_QUANTUM, 0, false};
    cpu->ticks_left = ticks;
    cpu->jit->Run();
    // These leave pc after the instruction.
    if (cpu->stop.reason == DYN_BREAKPOINT || cpu->stop.reason == DYN_FETCH_FAULT || (cpu->stop.reason == DYN_UNDEFINED && cpu->stop.addr != 0))
        cpu->jit->SetPC(cpu->stop.addr);
    *stop = cpu->stop;
}

bool dyn_touching(void) { return dyn_cpu::touching != nullptr; }
void dyn_touch_failed(void) {
    dyn_cpu::jump *back = dyn_cpu::touching;
    dyn_cpu::touching = nullptr;
    __builtin_longjmp(*back, 1);
}
uint64_t dyn_slow_path(const struct dyn_cpu *cpu, uint64_t host_pc) { return cpu->jit->SlowPath(host_pc); }

void dyn_invalidate(struct dyn_cpu *cpu, uint64_t addr, uint64_t size) { cpu->jit->InvalidateCacheRange(addr, size); }
}
