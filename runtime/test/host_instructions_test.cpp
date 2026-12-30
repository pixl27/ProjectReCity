#include "host_instructions.h"

#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}
}  // namespace

int main() {
    using rt::host_instructions::emulate_length;
    const char* name = nullptr;
    {
        const unsigned char clwb[] = {0x66, 0x41, 0x0F, 0xAE, 0x31};
        check(emulate_length(clwb, sizeof(clwb), &name) == 5 && name && std::strcmp(name, "CLWB") == 0,
              "66 41 0F AE 31 is CLWB, 5 bytes");
    }
    {
        const unsigned char clwb_disp[] = {0x66, 0x0F, 0xAE, 0x35, 1, 2, 3, 4};
        check(emulate_length(clwb_disp, sizeof(clwb_disp), &name) == 8, "CLWB with RIP-relative disp32");
    }
    {
        const unsigned char clzero[] = {0x0F, 0x01, 0xFC};
        check(emulate_length(clzero, sizeof(clzero), &name) == 3 && name && std::strcmp(name, "CLZERO") == 0,
              "0F 01 FC is CLZERO");
    }
    {
        const unsigned char mon[] = {0x0F, 0x01, 0xFA};
        check(emulate_length(mon, sizeof(mon), &name) == 3 && name && std::strcmp(name, "MONITORX") == 0,
              "0F 01 FA is MONITORX");
    }
    {
        const unsigned char other[] = {0x90, 0x90, 0x90};
        check(emulate_length(other, sizeof(other), &name) == 0, "NOP is not emulated");
    }
    using rt::host_instructions::Sse4aInstruction;
    using rt::host_instructions::Sse4aOp;
    using rt::host_instructions::decode_sse4a;
    using rt::host_instructions::emulate_sse4a;
    {
        // INSERTQ xmm0, xmm1, 0x10, 0x10: F2 0F 78 /r ib ib.
        const unsigned char insertq_imm[] = {0xF2, 0x0F, 0x78, 0xC1, 0x10, 0x10};
        check(emulate_length(insertq_imm, sizeof(insertq_imm), &name) == 6 && name &&
                  std::strcmp(name, "INSERTQ") == 0,
              "F2 0F 78 C1 10 10 is INSERTQ, 6 bytes");
        Sse4aInstruction instruction;
        check(decode_sse4a(insertq_imm, sizeof(insertq_imm), instruction) &&
                  instruction.op == Sse4aOp::Insertq && !instruction.register_form &&
                  instruction.destination == 0 && instruction.source == 1 && instruction.length == 0x10 &&
                  instruction.index == 0x10 && instruction.size == 6,
              "INSERTQ immediate decode: dest xmm0, source xmm1, len 16, index 16");
        std::uint64_t low = 0x1122334455667788ull;
        std::uint64_t high = 0xFFFFFFFFFFFFFFFFull;
        emulate_sse4a(instruction, low, high, 0xAABBCCDDEEFF0011ull, 0);
        check(low == 0x1122334400117788ull && high == 0, "INSERTQ inserts the low 16 bits at bit 16");
    }
    {
        // EXTRQ xmm0, 8, 8: 66 0F 78 /0 ib ib.
        const unsigned char extrq_imm[] = {0x66, 0x0F, 0x78, 0xC0, 0x08, 0x08};
        check(emulate_length(extrq_imm, sizeof(extrq_imm), &name) == 6 && name &&
                  std::strcmp(name, "EXTRQ") == 0,
              "66 0F 78 C0 08 08 is EXTRQ, 6 bytes");
        Sse4aInstruction instruction;
        check(decode_sse4a(extrq_imm, sizeof(extrq_imm), instruction) && instruction.op == Sse4aOp::Extrq &&
                  !instruction.register_form && instruction.destination == 0 && instruction.source == 0 &&
                  instruction.length == 8 && instruction.index == 8,
              "EXTRQ immediate decode: dest xmm0, len 8, index 8");
        std::uint64_t low = 0x1122334455667788ull;
        std::uint64_t high = 0xDEADBEEFCAFEBABEull;
        emulate_sse4a(instruction, low, high, 0, 0);
        check(low == 0x77ull && high == 0, "EXTRQ extracts 8 bits at bit 8 and clears the upper quadword");
    }
    {
        // EXTRQ xmm0, xmm0 (register form: length and index are bits [5:0] and [13:8] of the source).
        const unsigned char extrq_reg[] = {0x66, 0x0F, 0x79, 0xC0};
        Sse4aInstruction instruction;
        check(decode_sse4a(extrq_reg, sizeof(extrq_reg), instruction) && instruction.op == Sse4aOp::Extrq &&
                  instruction.register_form && instruction.destination == 0 && instruction.source == 0 &&
                  instruction.size == 4,
              "EXTRQ register form decodes");
        std::uint64_t low = 0x1122334455667788ull;
        std::uint64_t high = 1;
        emulate_sse4a(instruction, low, high, 0x0808ull, 0);
        check(low == 0x77ull && high == 0, "EXTRQ register form takes length 8 and index 8 from the source");
    }
    {
        // INSERTQ xmm0, xmm0 (register form): length and index come from the source's bits [69:64] and [77:72]
        // -- its high quadword; the low quadword carries the bits to insert.
        const unsigned char insertq_reg[] = {0xF2, 0x0F, 0x79, 0xC0};
        Sse4aInstruction instruction;
        check(decode_sse4a(insertq_reg, sizeof(insertq_reg), instruction) &&
                  instruction.op == Sse4aOp::Insertq && instruction.register_form &&
                  instruction.destination == 0 && instruction.source == 0,
              "INSERTQ register form decodes");
        std::uint64_t low = 0x1122334455667788ull;
        std::uint64_t high = 1;
        emulate_sse4a(instruction, low, high, 0xAABBCCDDEEFF0011ull, 0x0000000000001010ull);
        check(low == 0x1122334400117788ull && high == 0,
              "INSERTQ register form takes length/index from the source's high quadword");
    }
    {
        // REX.R extends the destination to xmm8.
        const unsigned char insertq_rex[] = {0xF2, 0x44, 0x0F, 0x78, 0xC1, 0x03, 0x05};
        Sse4aInstruction instruction;
        check(decode_sse4a(insertq_rex, sizeof(insertq_rex), instruction) && instruction.destination == 8 &&
                  instruction.source == 1 && instruction.length == 3 && instruction.index == 5 &&
                  instruction.size == 7,
              "REX.R extends INSERTQ's destination to xmm8");
        const unsigned char bad_extrq[] = {0x66, 0x0F, 0x78, 0xC8, 0x08, 0x08};  // reg field 1, not /0
        check(!decode_sse4a(bad_extrq, sizeof(bad_extrq), instruction), "66 0F 78 /1 is not EXTRQ");
        check(emulate_length(bad_extrq, sizeof(bad_extrq), &name) == 0, "66 0F 78 /1 is not emulated");
        const unsigned char vmread[] = {0x0F, 0x78, 0xC0, 0x90};  // bare 0F 78 is VMREAD
        const unsigned char vmwrite[] = {0x0F, 0x79, 0xC0, 0x90};  // bare 0F 79 is VMWRITE
        check(!decode_sse4a(vmread, sizeof(vmread), instruction), "0F 78 without a 66/F2 prefix is not EXTRQ");
        check(emulate_length(vmread, sizeof(vmread), &name) == 0, "0F 78 without a prefix is not emulated");
        check(!decode_sse4a(vmwrite, sizeof(vmwrite), instruction), "0F 79 without a 66/F2 prefix is not INSERTQ");
        check(emulate_length(vmwrite, sizeof(vmwrite), &name) == 0, "0F 79 without a prefix is not emulated");
        const unsigned char insertq_rexb[] = {0xF2, 0x41, 0x0F, 0x79, 0xC1};  // REX.B: source xmm9
        check(decode_sse4a(insertq_rexb, sizeof(insertq_rexb), instruction) && instruction.register_form &&
                  instruction.destination == 0 && instruction.source == 9,
              "REX.B extends INSERTQ's register-form source to xmm9");
    }
    using rt::host_instructions::ClwbLoop;
    using rt::host_instructions::clwb_loop_end;
    using rt::host_instructions::decode_clwb_loop;
    {
        // clwb (%rax); add rax, 0x40; cmp rax, rcx; jbe back (FUN_14532f140 plane flush, 13 bytes).
        const unsigned char clwb_loop[] = {0x66, 0x0F, 0xAE, 0x30, 0x48, 0x83, 0xC0,
                                           0x40, 0x48, 0x39, 0xC8, 0x76, 0xF3};
        ClwbLoop loop;
        check(decode_clwb_loop(clwb_loop, sizeof(clwb_loop), loop) && loop.base == 0 && loop.limit == 1 &&
                  loop.inclusive && loop.size == 13,
              "clwb (%rax) add rax,0x40 cmp rax,rcx jbe loop decodes: base rax, limit rcx, 13 bytes");
        check(clwb_loop_end(0, 0x100, true) == 0x140, "CLWB loop (jbe) leaves the cursor at limit+0x40");
        check(clwb_loop_end(0x200, 0x100, true) == 0x240,
              "CLWB loop (jbe) runs once when the cursor starts past the limit");
    }
    {
        // REX.B form: clwb (%r9); add r9, 0x40; cmp r9, rax; jbe back (0x144ECC84A, 14 bytes).
        const unsigned char clwb_loop_r9[] = {0x66, 0x41, 0x0F, 0xAE, 0x31, 0x49, 0x83,
                                              0xC1, 0x40, 0x49, 0x39, 0xC1, 0x76, 0xF2};
        ClwbLoop loop;
        check(decode_clwb_loop(clwb_loop_r9, sizeof(clwb_loop_r9), loop) && loop.base == 9 && loop.limit == 0 &&
                  loop.inclusive && loop.size == 14,
              "clwb (%r9) add r9,0x40 cmp r9,rax jbe loop decodes: base r9, limit rax, 14 bytes");
        // jb (exclusive) form of the same body: base 0, limit 0x100 -> stops at 0x100.
        const unsigned char clwb_loop_jb[] = {0x66, 0x0F, 0xAE, 0x30, 0x48, 0x83, 0xC0,
                                              0x40, 0x48, 0x39, 0xC8, 0x72, 0xF3};
        ClwbLoop jb;
        check(decode_clwb_loop(clwb_loop_jb, sizeof(clwb_loop_jb), jb) && !jb.inclusive && jb.size == 13,
              "clwb loop with jb decodes as exclusive");
        check(clwb_loop_end(0, 0x100, false) == 0x100, "CLWB loop (jb) stops at the limit");
        // Negative shapes: a clwb with a displacement, and a branch that does not land on the clwb.
        const unsigned char lone_clwb[] = {0x66, 0x0F, 0xAE, 0x35, 1, 2, 3, 4};
        check(!decode_clwb_loop(lone_clwb, sizeof(lone_clwb), loop), "clwb with disp32 is not the flush loop");
        const unsigned char wrong_target[] = {0x66, 0x0F, 0xAE, 0x30, 0x48, 0x83, 0xC0,
                                              0x40, 0x48, 0x39, 0xC8, 0x76, 0xF2};
        check(!decode_clwb_loop(wrong_target, sizeof(wrong_target), loop), "jcc not landing on the clwb is rejected");
    }
#if defined(_WIN32)
    {
        // Run the real instruction on this CPU: an Intel host raises #UD and the vectored handler installed by
        // install_emulation() must execute it; an AMD host runs it natively with the same result.
        using RunFn = void (*)(void*, const void*);
        auto* code = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        check(code != nullptr, "VirtualAlloc for the SSE4a execution test");
        if (code) {
            // movdqu xmm0, [rcx]; movdqu xmm1, [rdx]; insertq xmm0, xmm1, 0x10, 0x10; movdqu [rcx], xmm0; ret
            static const unsigned char insertq_program[] = {
                0xF3, 0x0F, 0x6F, 0x01, 0xF3, 0x0F, 0x6F, 0x0A, 0xF2, 0x0F, 0x78, 0xC1,
                0x10, 0x10, 0xF3, 0x0F, 0x7F, 0x01, 0xC3};
            std::memcpy(code, insertq_program, sizeof(insertq_program));
            FlushInstructionCache(GetCurrentProcess(), code, sizeof(insertq_program));
            alignas(16) std::uint64_t destination[2] = {0x1122334455667788ull, 0xFFFFFFFFFFFFFFFFull};
            alignas(16) const std::uint64_t source[2] = {0xAABBCCDDEEFF0011ull, 0};
            check(rt::host_instructions::install_emulation(), "install_emulation adds the vectored handler");
            reinterpret_cast<RunFn>(code)(destination, source);
            check(destination[0] == 0x1122334400117788ull && destination[1] == 0,
                  "executed INSERTQ produces the emulated result on an Intel host");

            // movdqu xmm0, [rcx]; extrq xmm0, 8, 8; movdqu [rcx], xmm0; ret
            static const unsigned char extrq_program[] = {0xF3, 0x0F, 0x6F, 0x01, 0x66, 0x0F, 0x78, 0xC0,
                                                          0x08, 0x08, 0xF3, 0x0F, 0x7F, 0x01, 0xC3};
            std::memcpy(code, extrq_program, sizeof(extrq_program));
            FlushInstructionCache(GetCurrentProcess(), code, sizeof(extrq_program));
            alignas(16) std::uint64_t field[2] = {0x1122334455667788ull, 0xDEADBEEFCAFEBABEull};
            reinterpret_cast<RunFn>(code)(field, nullptr);
            check(field[0] == 0x77ull && field[1] == 0, "executed EXTRQ produces the emulated result on an Intel host");

            // mov rax, buf; mov rcx, buf+0x80; clzero; add rax, 0x40; cmp rax, rcx; jb back; ret -- the canonical
            // zeroing loop completes in one trap on an Intel host and runs natively on an AMD one.
            auto* buf = static_cast<unsigned char*>(
                VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            check(buf != nullptr, "VirtualAlloc for the CLZERO loop test");
            if (buf) {
                std::memset(buf, 0xAA, 0x82);
                unsigned char clzero_program[64];
                std::size_t cn = 0;
                auto emit_u64 = [&](std::uint64_t v) {
                    std::memcpy(clzero_program + cn, &v, 8);
                    cn += 8;
                };
                clzero_program[cn++] = 0x48;
                clzero_program[cn++] = 0xB8;  // mov rax, imm64
                emit_u64(reinterpret_cast<std::uint64_t>(buf));
                clzero_program[cn++] = 0x48;
                clzero_program[cn++] = 0xB9;  // mov rcx, imm64
                emit_u64(reinterpret_cast<std::uint64_t>(buf) + 0x80);
                static const unsigned char clzero_loop[] = {
                    0x0F, 0x01, 0xFC,        // clzero
                    0x48, 0x83, 0xC0, 0x40,  // add rax, 0x40
                    0x48, 0x39, 0xC8,        // cmp rax, rcx
                    0x72, 0xF4,              // jb -12, back to the clzero
                };
                std::memcpy(clzero_program + cn, clzero_loop, sizeof(clzero_loop));
                cn += sizeof(clzero_loop);
                clzero_program[cn++] = 0xC3;  // ret
                std::memcpy(code, clzero_program, cn);
                FlushInstructionCache(GetCurrentProcess(), code, cn);
                reinterpret_cast<RunFn>(code)(nullptr, nullptr);
                bool zeroed = true;
                for (int i = 0; i < 0x80; ++i) zeroed = zeroed && buf[i] == 0;
                check(zeroed && buf[0x80] == 0xAA && buf[0x81] == 0xAA,
                      "executed CLZERO loop zeroes its 128-byte range and leaves the rest alone");
                VirtualFree(buf, 0, MEM_RELEASE);
            }

            // mov rax, rcx; clwb (rax); add rax, 0x40; cmp rax, rdx; jbe -13; ret -- the canonical CLWB flush loop
            // completes in one trap on an Intel host and runs natively on an AMD one; either way the cursor ends
            // where clwb_loop_end says.
            auto* flush = static_cast<unsigned char*>(
                VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            check(flush != nullptr, "VirtualAlloc for the CLWB loop test");
            if (flush) {
                static const unsigned char clwb_program[] = {0x48, 0x89, 0xC8, 0x66, 0x0F, 0xAE, 0x30, 0x48, 0x83,
                                                             0xC0, 0x40, 0x48, 0x39, 0xD0, 0x76, 0xF3, 0xC3};
                std::memcpy(code, clwb_program, sizeof(clwb_program));
                FlushInstructionCache(GetCurrentProcess(), code, sizeof(clwb_program));
                using LoopFn = unsigned long long (*)(unsigned long long, unsigned long long);
                const unsigned long long base = reinterpret_cast<unsigned long long>(flush);
                const unsigned long long end = base + 0x100;
                const unsigned long long got = reinterpret_cast<LoopFn>(code)(base, end);
                check(got == clwb_loop_end(base, end, true),
                      "executed CLWB flush loop leaves the cursor at clwb_loop_end");
                VirtualFree(flush, 0, MEM_RELEASE);
            }
            VirtualFree(code, 0, MEM_RELEASE);
        }
    }
#endif
    if (g_failures) return 1;
    std::printf("host_instructions_test: all checks passed\n");
    return 0;
}
