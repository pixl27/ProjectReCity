#include "host_instructions.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace rt::host_instructions {

namespace {

bool is_legacy_prefix(std::uint8_t b) {
    switch (b) {
    case 0x26: case 0x2E: case 0x36: case 0x3E: case 0x64: case 0x65: case 0x66: case 0x67:
    case 0xF0: case 0xF2: case 0xF3:
        return true;
    default:
        return false;
    }
}

// Instruction length for the ModRM/SIB/displacement tail starting at `code[at]`.
std::size_t modrm_length(const std::uint8_t* code, std::size_t available, std::size_t at) {
    if (at >= available) return 0;
    const std::uint8_t modrm = code[at++];
    const unsigned mod = modrm >> 6, rm = modrm & 7;
    if (mod == 3) return at;
    if (rm == 4) {
        if (at >= available) return 0;
        const std::uint8_t sib = code[at++];
        const unsigned base = sib & 7;
        if (mod == 0 && base == 5) return at + 4;
    }
    if (mod == 0 && rm == 5) return at + 4;
    if (mod == 1) return at + 1;
    if (mod == 2) return at + 4;
    return at;
}

}  // namespace

bool decode_sse4a(const std::uint8_t* code, std::size_t available, Sse4aInstruction& out) {
    out = {};
    if (!code || available < 4) return false;
    std::size_t at = 0;
    bool has_66 = false, has_f2 = false;
    while (at < available && is_legacy_prefix(code[at])) {
        if (code[at] == 0x66) has_66 = true;
        if (code[at] == 0xF2) has_f2 = true;
        ++at;
    }
    if (has_66 == has_f2) return false;  // exactly one of 66 (EXTRQ) or F2 (INSERTQ) selects the instruction
    std::uint8_t rex = 0;
    if (at < available && (code[at] & 0xF0) == 0x40) rex = code[at++];
    if (at + 3 > available) return false;
    if (code[at] != 0x0F) return false;
    const std::uint8_t opcode = code[at + 1];
    if (opcode != 0x78 && opcode != 0x79) return false;
    const std::uint8_t modrm = code[at + 2];
    if ((modrm >> 6) != 3) return false;  // register-direct only
    const unsigned reg_field = (modrm >> 3) & 7u;
    const unsigned reg = reg_field | ((rex & 0x04) ? 8u : 0u);
    const unsigned rm = (modrm & 7u) | ((rex & 0x01) ? 8u : 0u);
    Sse4aInstruction instruction;
    instruction.op = has_66 ? Sse4aOp::Extrq : Sse4aOp::Insertq;
    instruction.register_form = opcode == 0x79;
    std::size_t size = at + 3;
    if (opcode == 0x78) {
        if (size + 2 > available) return false;
        instruction.length = code[size];
        instruction.index = code[size + 1];
        size += 2;
        if (instruction.op == Sse4aOp::Extrq) {
            if (reg_field != 0) return false;  // /0: the reg field is an opcode extension
            instruction.destination = static_cast<std::uint8_t>(rm);
            instruction.source = instruction.destination;
        } else {
            instruction.destination = static_cast<std::uint8_t>(reg);
            instruction.source = static_cast<std::uint8_t>(rm);
        }
    } else {
        instruction.destination = static_cast<std::uint8_t>(reg);
        instruction.source = static_cast<std::uint8_t>(rm);
    }
    instruction.size = size;
    out = instruction;
    return true;
}

void emulate_sse4a(const Sse4aInstruction& instruction, std::uint64_t& destination_low,
                   std::uint64_t& destination_high, std::uint64_t source_low, std::uint64_t source_high) {
    std::uint8_t raw_length = instruction.length;
    std::uint8_t raw_index = instruction.index;
    if (instruction.register_form) {
        // EXTRQ xmm1, xmm2: length = xmm2[5:0], index = xmm2[13:8] (the low quadword). INSERTQ xmm1, xmm2:
        // length = xmm2[69:64], index = xmm2[77:72] -- the high quadword, because the low one carries the bits
        // INSERTQ inserts.
        const std::uint64_t fields = instruction.op == Sse4aOp::Insertq ? source_high : source_low;
        raw_length = static_cast<std::uint8_t>(fields & 0x3Fu);
        raw_index = static_cast<std::uint8_t>((fields >> 8) & 0x3Fu);
    }
    const unsigned length = raw_length & 63u;
    const unsigned index = raw_index & 63u;
    const unsigned n = length ? length : 64u;  // a length of 0 means 64
    const std::uint64_t field_mask = n == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << n) - 1u);
    if (instruction.op == Sse4aOp::Extrq) {
        destination_low = index >= 64u ? 0 : ((destination_low >> index) & field_mask);
    } else if (instruction.op == Sse4aOp::Insertq) {
        // Fields running past bit 63 are undefined on the hardware; the bits that fit are kept.
        const std::uint64_t mask = index >= 64u ? 0 : (field_mask << index);
        destination_low = (destination_low & ~mask) | ((source_low & field_mask) << index);
    }
    destination_high = 0;  // the upper quadword is undefined; Zen 5 writes zero
}

bool decode_clwb_loop(const std::uint8_t* code, std::size_t available, ClwbLoop& out) {
    out = {};
    if (!code || available < 13) return false;
    if (code[0] != 0x66) return false;
    std::size_t at = 1;
    std::uint8_t rex = 0;
    if ((code[at] & 0xF0) == 0x40) rex = code[at++];
    if (at + 3 > available || code[at] != 0x0F || code[at + 1] != 0xAE) return false;
    const std::uint8_t modrm = code[at + 2];
    at += 3;
    if ((modrm >> 6) != 0 || ((modrm >> 3) & 7) != 6) return false;  // clwb [base], no displacement
    if ((modrm & 7u) == 4) return false;                             // SIB: not this loop
    const unsigned base = (modrm & 7u) | ((rex & 0x01) ? 8u : 0u);
    if (at + 9 > available) return false;
    // add base, 0x40
    const std::uint8_t add_rex = code[at];
    if ((add_rex & 0xF8) != 0x48 || (add_rex & 1u) != (base >> 3)) return false;
    if (code[at + 1] != 0x83 || (code[at + 2] & 0xF8) != 0xC0 || (code[at + 2] & 7u) != (base & 7u) ||
        code[at + 3] != 0x40)
        return false;
    at += 4;
    // cmp base, <limit gpr>
    const std::uint8_t cmp_rex = code[at];
    if ((cmp_rex & 0xF8) != 0x48 || (cmp_rex & 1u) != (base >> 3)) return false;
    if (code[at + 1] != 0x39) return false;
    const std::uint8_t cmp_modrm = code[at + 2];
    if ((cmp_modrm >> 6) != 3 || (cmp_modrm & 7u) != (base & 7u)) return false;
    const unsigned limit = (((cmp_rex >> 2) & 1u) << 3) | ((cmp_modrm >> 3) & 7u);
    at += 3;
    // jbe/jb back to the clwb
    const std::uint8_t jcc = code[at];
    if (jcc != 0x76 && jcc != 0x72) return false;
    const std::int8_t rel = static_cast<std::int8_t>(code[at + 1]);
    if (static_cast<std::ptrdiff_t>(at) + 2 + rel != 0) return false;
    at += 2;
    out.base = static_cast<std::uint8_t>(base);
    out.limit = static_cast<std::uint8_t>(limit);
    out.inclusive = jcc == 0x76;
    out.size = at;
    return true;
}

std::uint64_t clwb_loop_end(std::uint64_t base, std::uint64_t limit, bool inclusive) {
    // The body runs once before the test (do-while); then the cursor advances by 0x40 per line until the
    // comparison fails.
    std::uint64_t iterations = 1;
    if (inclusive ? (base <= limit) : (base < limit)) {
        const std::uint64_t span = inclusive ? (limit - base) : (limit - 1 - base);
        iterations = span / 0x40 + 1;
    }
    return base + iterations * 0x40;
}

std::size_t emulate_length(const std::uint8_t* code, std::size_t available, const char** name) {
    if (!code || available < 3) return 0;
    Sse4aInstruction sse4a;
    if (decode_sse4a(code, available, sse4a)) {
        if (name) *name = sse4a.op == Sse4aOp::Extrq ? "EXTRQ" : "INSERTQ";
        return sse4a.size;
    }
    std::size_t i = 0;
    bool has_66 = false;
    while (i < available && is_legacy_prefix(code[i])) {
        if (code[i] == 0x66) has_66 = true;
        ++i;
    }
    if (i < available && (code[i] & 0xF0) == 0x40) ++i;  // REX
    // CLZERO: 0F 01 FC (zeros the 64-byte cache line at RAX).
    if (i + 2 < available && code[i] == 0x0F && code[i + 1] == 0x01 && code[i + 2] == 0xFC) {
        if (name) *name = "CLZERO";
        return i + 3;
    }
    // MONITORX/MWAITX: 0F 01 FA/FB; both only affect the monitor state the PC has no equivalent for.
    if (i + 2 < available && code[i] == 0x0F && code[i + 1] == 0x01 &&
        (code[i + 2] == 0xFA || code[i + 2] == 0xFB)) {
        if (name) *name = code[i + 2] == 0xFA ? "MONITORX" : "MWAITX";
        return i + 3;
    }
    if (i + 1 >= available || code[i] != 0x0F || code[i + 1] != 0xAE) return 0;
    const std::size_t modrm_at = i + 2;
    if (modrm_at >= available) return 0;
    // CLWB is 66 0F AE /6. (CLFLUSH is 0F AE /7 and CLFLUSHOPT is 66 0F AE /7.)
    if (has_66 && ((code[modrm_at] >> 3) & 7) == 6) {
        const std::size_t len = modrm_length(code, available, modrm_at);
        if (len) {
            if (name) *name = "CLWB";
            return len;
        }
    }
    return 0;
}

#if defined(_WIN32)

namespace {

void zero_clzero_line(std::uint64_t address) {
    if (!address) return;
    auto* line = reinterpret_cast<volatile std::uint64_t*>(address);
    for (int i = 0; i < 8; ++i) line[i] = 0;
}

std::uint64_t& context_gpr(CONTEXT& ctx, unsigned reg) {
    switch (reg & 15) {
    case 0: return ctx.Rax;
    case 1: return ctx.Rcx;
    case 2: return ctx.Rdx;
    case 3: return ctx.Rbx;
    case 4: return ctx.Rsp;
    case 5: return ctx.Rbp;
    case 6: return ctx.Rsi;
    case 7: return ctx.Rdi;
    case 8: return ctx.R8;
    case 9: return ctx.R9;
    case 10: return ctx.R10;
    case 11: return ctx.R11;
    case 12: return ctx.R12;
    case 13: return ctx.R13;
    case 14: return ctx.R14;
    default: return ctx.R15;
    }
}

M128A& xmm_register(CONTEXT& ctx, unsigned reg) {
    switch (reg & 15) {
    case 0: return ctx.Xmm0;
    case 1: return ctx.Xmm1;
    case 2: return ctx.Xmm2;
    case 3: return ctx.Xmm3;
    case 4: return ctx.Xmm4;
    case 5: return ctx.Xmm5;
    case 6: return ctx.Xmm6;
    case 7: return ctx.Xmm7;
    case 8: return ctx.Xmm8;
    case 9: return ctx.Xmm9;
    case 10: return ctx.Xmm10;
    case 11: return ctx.Xmm11;
    case 12: return ctx.Xmm12;
    case 13: return ctx.Xmm13;
    case 14: return ctx.Xmm14;
    default: return ctx.Xmm15;
    }
}

// The title's zeroing loops are `clzero; add rax, 0x40; cmp rax, <GPR>; jb <clzero>` (12 bytes). On a host without
// CLZERO every 64-byte line traps (about 460 exceptions per call, and 5 calls per frame). Recognizing the loop here
// zeroes its whole range at once and resumes after the branch, instead of trapping once per line.
bool emulate_clzero_loop(CONTEXT& ctx, const std::uint8_t* p) {
    if ((reinterpret_cast<std::uintptr_t>(p) & 0xFFF) > 0x1000 - 12) return false;
    if (p[0] != 0x0F || p[1] != 0x01 || p[2] != 0xFC) return false;
    if (p[3] != 0x48 || p[4] != 0x83 || p[5] != 0xC0 || p[6] != 0x40) return false;  // add rax, 0x40
    if ((p[7] != 0x48 && p[7] != 0x4C) || p[8] != 0x39) return false;                 // cmp rax, r64
    if ((p[9] & 0xC7) != 0xC0) return false;                                         // ModRM: mod 3, rm rax
    if (p[10] != 0x72 || p[11] != 0xF4) return false;                                // jb back to p
    const unsigned reg = ((p[7] & 0x04) ? 8u : 0u) | ((p[9] >> 3) & 7u);
    const std::uint64_t limit = context_gpr(ctx, reg);
    std::uint64_t a = ctx.Rax;
    if (limit > a) {
        while (a < limit) {
            zero_clzero_line(a);
            a += 0x40;
        }
    } else {
        zero_clzero_line(a);
        a += 0x40;
    }
    ctx.Rax = a;
    ctx.Rip = reinterpret_cast<DWORD64>(p + 12);
    return true;
}

// The title's CLWB flush loops are `clwb (base); add base, 0x40; cmp base, <gpr>; jbe|jb <clwb>`: five of them in
// the movie player's plane flush (FUN_14532f140), which runs from the state-13 intro tick, and one early in boot.
// On a host without CLWB every 64-byte line traps: a 4K movie plane is ~130k exceptions per tick and the intro tick
// spends seconds per frame here. CLWB only affects cache state, so recognize the loop and leave the base register
// where the loop would, in one trap. `code` is the page-guarded copy of the instruction bytes at `rip`.
bool apply_clwb_loop(CONTEXT& ctx, const std::uint8_t* rip, const std::uint8_t* code, std::size_t available) {
    ClwbLoop loop;
    if (!decode_clwb_loop(code, available, loop)) return false;
    const std::uint64_t limit = context_gpr(ctx, loop.limit);
    if (limit > ~std::uint64_t{0} - 0x40) return false;  // not a real range
    const std::uint64_t from = context_gpr(ctx, loop.base);
    const std::uint64_t to = clwb_loop_end(from, limit, loop.inclusive);
    context_gpr(ctx, loop.base) = to;
    ctx.Rip = reinterpret_cast<DWORD64>(rip + loop.size);
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::fprintf(stderr, "[rt] cpu: CLWB flush loop at rip=%p cursor 0x%llx -> 0x%llx (limit 0x%llx)\n",
                     static_cast<const void*>(rip), static_cast<unsigned long long>(from),
                     static_cast<unsigned long long>(to), static_cast<unsigned long long>(limit));
    }
    return true;
}

// Copies up to `want` bytes from `p` into `out` and returns the count readable without faulting: an instruction
// in the last bytes of a page can straddle into an unmapped page, and the handler must not fault itself. The
// handler runs without an SEH scope (clang-cl with /EHsc compiles __try out), so the next page is probed with
// VirtualQuery instead of catching the fault.
std::size_t copy_readable(const std::uint8_t* p, std::size_t want, std::uint8_t* out) {
    const std::uintptr_t headroom = 0x1000 - (reinterpret_cast<std::uintptr_t>(p) & 0xFFF);
    if (headroom >= want) {
        std::memcpy(out, p, want);
        return want;
    }
    std::memcpy(out, p, headroom);
    const auto* next = reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(p) + headroom);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(next, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) return headroom;
    const DWORD protection = mbi.Protect & 0xFF;
    if ((mbi.Protect & PAGE_GUARD) != 0 || protection == PAGE_NOACCESS || protection == PAGE_EXECUTE)
        return headroom;
    std::memcpy(out + headroom, next, want - headroom);
    return want;
}

void log_emulated(const char* name, const void* rip, std::size_t len) {
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
        std::fprintf(stderr, "[rt] cpu: %s emulated at rip=%p (stepped over %zu byte%s)\n", name, rip, len,
                     len == 1 ? "" : "s");
    }
}

LONG CALLBACK illegal_instruction_handler(PEXCEPTION_POINTERS info) {
    if (!info || !info->ExceptionRecord || !info->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    auto* ctx = info->ContextRecord;
    const auto* rip = reinterpret_cast<const std::uint8_t*>(ctx->Rip);
    if (!rip) return EXCEPTION_CONTINUE_SEARCH;
    std::uint8_t code[15];
    const std::size_t available = copy_readable(rip, sizeof(code), code);
    Sse4aInstruction instruction;
    if (decode_sse4a(code, available, instruction)) {
        M128A& destination = xmm_register(*ctx, instruction.destination);
        const M128A& source = xmm_register(*ctx, instruction.source);
        std::uint64_t low = destination.Low;
        std::uint64_t high = destination.High;
        emulate_sse4a(instruction, low, high, source.Low, source.High);
        destination.Low = low;
        destination.High = high;
        ctx->Rip += static_cast<DWORD64>(instruction.size);
        log_emulated(instruction.op == Sse4aOp::Extrq ? "EXTRQ" : "INSERTQ", rip, instruction.size);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const char* name = nullptr;
    const std::size_t len = emulate_length(code, available, &name);
    if (!len) return EXCEPTION_CONTINUE_SEARCH;
    if (name && std::strcmp(name, "CLZERO") == 0) {
        // CLZERO is not a hint: it zeroes the 64-byte line at RAX. Stepping over it leaves the caller's memory
        // uncleared (the title zeroes a kernel/command context with CLZERO loops every frame).
        if (!emulate_clzero_loop(*ctx, rip)) {
            zero_clzero_line(ctx->Rax);
            ctx->Rip += static_cast<DWORD64>(len);
        }
    } else if (name && std::strcmp(name, "CLWB") == 0) {
        // A lone CLWB is a no-op hint; inside the canonical flush loop, complete the whole range in one trap.
        if (apply_clwb_loop(*ctx, rip, code, available)) return EXCEPTION_CONTINUE_EXECUTION;
        ctx->Rip += static_cast<DWORD64>(len);
    } else {
        ctx->Rip += static_cast<DWORD64>(len);
    }
    log_emulated(name ? name : "instruction", rip, len);
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

bool install_emulation() {
    static bool installed = false;
    if (installed) return true;
    installed = AddVectoredExceptionHandler(1, &illegal_instruction_handler) != nullptr;
    return installed;
}

#else

bool install_emulation() { return false; }

#endif

}  // namespace rt::host_instructions
