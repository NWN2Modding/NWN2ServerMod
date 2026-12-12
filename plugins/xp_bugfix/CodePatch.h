#pragma once
// Mid-function code patching for the x64 server.
//
// Detours hooks function entry points, which is the wrong tool here. Most of xp_bugfix patches the
// *middle* of a function - a few instructions inside a loop - and rejoins it, which upstream did
// with __declspec(naked) inline assembly. MSVC has no inline assembly on x64, so the trampolines are
// built as machine code at runtime instead: each Emitter call below is one instruction, with its
// assembly in the comment beside it, so the output can be reviewed against a disassembler.
//
// Three rules every patch built from these follows:
//
//   1. Find the site by pattern, then *verify every byte that gets overwritten or replayed*, and
//      refuse to patch on any mismatch. A wrong guess here faults the server; a refusal just leaves
//      the server stock.
//   2. Trampolines live within +/-2 GB of the server image, so the patch site needs only a 5-byte
//      `jmp rel32`. A plugin DLL can load anywhere in the 64-bit address space, so this is not
//      automatic - see NearRegion.
//   3. Patch at plugin initialisation, before the server runs a frame. The site is rewritten in
//      place without suspending anything, which is only safe while nothing is executing it.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xpbugfix
{
    /// Executable memory close enough to the server image for an E9 jump to reach it.
    class NearRegion
    {
    public:
        /// Reserves and commits `size` bytes within rel32 reach of `nearAddress`, writable until
        /// Seal is called.
        bool Allocate(const void* nearAddress, size_t size, std::string& error);

        /// Hands out the next `size` bytes, 16-byte aligned. Null once the region is exhausted.
        uint8_t* Take(size_t size);

        /// Makes the region read+execute only, and flushes the instruction cache. Call once, after
        /// every trampoline has been written.
        bool Seal(std::string& error);

        uint8_t* Base() const { return _base; }

    private:
        uint8_t* _base = nullptr;
        size_t _size = 0;
        size_t _used = 0;
    };

    /// The address ranges of every NearRegion allocated so far, as "0xA-0xB, ...". Samplers see
    /// time spent there as outside any module.
    std::string DescribeRegions();

    /// Accumulates machine code. Nothing in it is position-dependent except JmpAbs, which encodes
    /// its own absolute target, so the bytes can be copied anywhere.
    class Emitter
    {
    public:
        void Bytes(std::initializer_list<uint8_t> bytes) { _code.insert(_code.end(), bytes); }
        void Bytes(std::span<const uint8_t> bytes) { _code.insert(_code.end(), bytes.begin(), bytes.end()); }

        void U32(uint32_t value);
        void U64(uint64_t value);

        /// mov rax, imm64 ; call rax
        void CallAbs(const void* target);

        /// jmp qword ptr [rip+0] ; dq target - a 14-byte jump that reaches anywhere.
        void JmpAbs(const void* target);

        size_t Size() const { return _code.size(); }

        /// Copies the code into `destination`, which must have room for Size() bytes.
        void CopyTo(uint8_t* destination) const;

    private:
        std::vector<uint8_t> _code;
    };

    /// True if a 5-byte `jmp rel32` written at `from` can reach `to`.
    bool InJumpRange(const void* from, const void* to);

    /// Overwrites `length` bytes at `site` with `jmp rel32 to`, filling the remainder with int3 so
    /// that anything jumping into the middle of the old instructions traps instead of running
    /// garbage. `length` must be at least 5.
    bool WriteJump(uint8_t* site, size_t length, const void* to, std::string& error);

    /// The target of a rel32 branch: `insn` is the instruction's first byte, the displacement sits
    /// at `insn + dispOffset`, and the instruction is `insnLength` bytes long.
    const uint8_t* Rel32Target(const uint8_t* insn, size_t dispOffset, size_t insnLength);

    /// Reads a little-endian uint32 out of code, e.g. a displacement embedded in an instruction.
    uint32_t ReadU32(const uint8_t* at);

    /// True if the bytes at `at` equal `expected` exactly.
    bool BytesEqual(const uint8_t* at, std::span<const uint8_t> expected);

    /// Hex dump of `length` bytes at `at`, for logging a mismatch.
    std::string HexBytes(const uint8_t* at, size_t length);

    /// Overwrites code at `site` with `bytes` - for patches that are not a jump, such as turning a
    /// call into a NOP.
    bool WriteBytes(uint8_t* site, std::span<const uint8_t> bytes, std::string& error);

    /// Replaces the pointer at `slot` (an import address table entry, a vtable entry) with `value`,
    /// handing back what was there.
    bool SwapPointer(void** slot, void* value, void*& previous, std::string& error);

    /// The import address table entry through which `module` calls `function` in `dll`, or null.
    /// `function` is the name exactly as exported - mangled, for a C++ export. The DLL name is
    /// compared without regard to case.
    void** FindImportSlot(void* module, const char* dll, const char* function);
}
