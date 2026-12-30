// Host CPU instructions the console's Zen 2 core has and some Intel/PC CPUs lack.
//
// The retail executable uses CLWB (cache line write-back), CLZERO (zero a 64-byte line at RAX), and AMD's SSE4a
// bit-field instructions (INSERTQ/EXTRQ; the executable has 19 INSERTQ sites and the setup-flow pages reach them);
// an Intel host without them raises EXCEPTION_ILLEGAL_INSTRUCTION inside mapped game code
// (docs/retail_boot_intel_host.md). The runtime installs a vectored handler that recognises these instructions.
// CLWB and MONITORX/MWAITX only affect cache/monitor state and are stepped over; CLZERO zeroes its line, and the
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

// Install the once-per-process vectored exception handler. Returns false when it could not be added.
bool install_emulation();

}  // namespace rt::host_instructions
