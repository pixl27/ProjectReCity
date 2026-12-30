// Host CPU instructions the console's Zen 2 core has and some Intel/PC CPUs lack.
//
// The retail executable uses CLWB (cache line write-back), CLZERO (zero a 64-byte line at RAX), and AMD's SSE4a
// bit-field instructions (INSERTQ/EXTRQ; the executable has 19 INSERTQ sites and the setup-flow pages reach them);
// an Intel host without them raises EXCEPTION_ILLEGAL_INSTRUCTION inside mapped game code
// (docs/retail_boot_intel_host.md). The runtime installs a vectored handler that recognises these instructions.
// CLWB and MONITORX/MWAITX only affect cache/monitor state and are stepped over; the canonical CLWB flush loop
// covers its range in one trap instead of one exception per 64-byte line. CLZERO zeroes its line, and the
// canonical CLZERO zeroing loop is completed in one trap instead of one exception per line
// (docs/retail_boot_chain.md section 3.11). INSERTQ and EXTRQ operate on the low 64 bits of XMM registers and are
// emulated bit for bit.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rt::host_instructions {

// Decode one emulatable instruction at `code`; returns its byte length (0 if not one we emulate) and
// writes a short name to `*name` when non-null. Pure and testable without raising an exception.
std::size_t emulate_length(const std::uint8_t* code, std::size_t available, const char** name);

// AMD SSE4a bit-field instructions (no Intel CPU implements them): EXTRQ extracts a field from the low quadword
// of an XMM register down to bit 0; INSERTQ puts the low bits of a second register into a field of the first.
enum class Sse4aOp { None, Extrq, Insertq };

struct Sse4aInstruction {
    Sse4aOp op = Sse4aOp::None;
    // 0F 79: EXTRQ reads length and index from the source's bits [5:0] and [13:8] (its low quadword); INSERTQ
    // reads them from bits [69:64] and [77:72] of the source (the high quadword's first two bytes).
    bool register_form = false;
    std::uint8_t destination = 0;
    std::uint8_t source = 0;  // equals destination for EXTRQ's immediate form
    std::uint8_t length = 0;  // raw imm8, immediate forms only
    std::uint8_t index = 0;   // raw imm8, immediate forms only
    std::size_t size = 0;     // encoded length including prefixes
};

// Decode an SSE4a EXTRQ/INSERTQ at `code` (register forms only; the memory forms do not exist). Pure and
// testable without raising an exception.
bool decode_sse4a(const std::uint8_t* code, std::size_t available, Sse4aInstruction& out);

// Apply a decoded SSE4a instruction to the destination XMM register's low and high quadwords (`source_low` and
// `source_high` are the source register's low and high quadwords). The upper quadword is set to 0, as Zen 5
// writes it. Pure and testable.
void emulate_sse4a(const Sse4aInstruction& instruction, std::uint64_t& destination_low,
                   std::uint64_t& destination_high, std::uint64_t source_low, std::uint64_t source_high);

// A CLWB cache-line flush loop: `clwb (base); add base, 0x40; cmp base, <gpr>; jbe|jb <clwb>` (13 or 14 bytes
// with a REX prefix on the clwb). CLWB only affects cache state, so the whole loop can be skipped in one trap.
struct ClwbLoop {
    std::uint8_t base = 0;     // GPR holding the address cursor
    std::uint8_t limit = 0;    // GPR the cursor is compared against
    bool inclusive = true;     // jbe (true) or jb (false)
    std::size_t size = 0;      // loop bytes including the back branch
};

// Decode a CLWB flush loop at `code` (the branch must land on the clwb). Pure and testable without raising.
bool decode_clwb_loop(const std::uint8_t* code, std::size_t available, ClwbLoop& out);

// The cursor value the loop leaves in its base register after flushing the lines it covers.
std::uint64_t clwb_loop_end(std::uint64_t base, std::uint64_t limit, bool inclusive);

// Install the once-per-process vectored exception handler. Returns false when it could not be added.
bool install_emulation();

}  // namespace rt::host_instructions
