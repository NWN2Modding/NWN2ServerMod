#include "CodePatch.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstring>
#include <format>
#include <string_view>

namespace xpbugfix
{
    namespace
    {
        // How far from the image a trampoline may sit. rel32 reaches 2 GB; staying within 1.5 GB of
        // the patch site leaves room for the image itself (26 MB) and for rounding.
        constexpr uintptr_t kReach = 0x60000000;

        struct Range
        {
            uintptr_t base;
            size_t size;
        };
        Range g_regions[16]{};
        size_t g_regionCount = 0;
    }

    std::string DescribeRegions()
    {
        std::string out;
        for (size_t i = 0; i < g_regionCount; ++i)
        {
            out += std::format("{}0x{:016X}-0x{:016X}", i ? ", " : "", g_regions[i].base,
                               g_regions[i].base + g_regions[i].size);
        }
        return out;
    }

    bool NearRegion::Allocate(const void* nearAddress, size_t size, std::string& error)
    {
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);

        const uintptr_t granularity = info.dwAllocationGranularity;
        const uintptr_t page = info.dwPageSize;
        size = (size + page - 1) & ~(page - 1);

        const uintptr_t origin = reinterpret_cast<uintptr_t>(nearAddress);
        const uintptr_t minApp = reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
        const uintptr_t maxApp = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);

        uintptr_t low = origin > kReach ? origin - kReach : minApp;
        uintptr_t high = origin + kReach;
        if (low < minApp)  { low = minApp; }
        if (high > maxApp) { high = maxApp; }

        // Walk the address space region by region and take the first free block that fits.
        uintptr_t cursor = low;
        while (cursor < high)
        {
            MEMORY_BASIC_INFORMATION region{};
            if (::VirtualQuery(reinterpret_cast<void*>(cursor), &region, sizeof(region)) == 0)
            {
                break;
            }

            const uintptr_t regionStart = reinterpret_cast<uintptr_t>(region.BaseAddress);
            const uintptr_t regionEnd = regionStart + region.RegionSize;

            if (region.State == MEM_FREE)
            {
                const uintptr_t candidate = (regionStart + granularity - 1) & ~(granularity - 1);
                if (candidate + size <= regionEnd && candidate + size <= high)
                {
                    void* got = ::VirtualAlloc(reinterpret_cast<void*>(candidate), size,
                                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                    if (got)
                    {
                        _base = static_cast<uint8_t*>(got);
                        _size = size;
                        _used = 0;
                        if (g_regionCount < std::size(g_regions))
                        {
                            g_regions[g_regionCount++] = { candidate, size };
                        }
                        return true;
                    }
                }
            }

            cursor = regionEnd;
        }

        error = std::format("no free memory within 1.5 GB of 0x{:016X}", origin);
        return false;
    }

    uint8_t* NearRegion::Take(size_t size)
    {
        size_t start = (_used + 15) & ~size_t(15);
        if (!_base || start + size > _size)
        {
            return nullptr;
        }

        _used = start + size;
        return _base + start;
    }

    bool NearRegion::Seal(std::string& error)
    {
        DWORD old = 0;
        if (!::VirtualProtect(_base, _size, PAGE_EXECUTE_READ, &old))
        {
            error = std::format("VirtualProtect on the trampoline region failed: {}",
                                ::GetLastError());
            return false;
        }

        ::FlushInstructionCache(::GetCurrentProcess(), _base, _size);
        return true;
    }

    void Emitter::U32(uint32_t value)
    {
        for (int i = 0; i < 4; ++i)
        {
            _code.push_back(static_cast<uint8_t>(value >> (8 * i)));
        }
    }

    void Emitter::U64(uint64_t value)
    {
        for (int i = 0; i < 8; ++i)
        {
            _code.push_back(static_cast<uint8_t>(value >> (8 * i)));
        }
    }

    void Emitter::CallAbs(const void* target)
    {
        Bytes({ 0x48, 0xB8 });                          // mov  rax, imm64
        U64(reinterpret_cast<uint64_t>(target));
        Bytes({ 0xFF, 0xD0 });                          // call rax
    }

    void Emitter::JmpAbs(const void* target)
    {
        Bytes({ 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 });  // jmp  qword ptr [rip+0]
        U64(reinterpret_cast<uint64_t>(target));        // dq   target
    }

    void Emitter::CopyTo(uint8_t* destination) const
    {
        std::memcpy(destination, _code.data(), _code.size());
    }

    bool InJumpRange(const void* from, const void* to)
    {
        const int64_t delta = reinterpret_cast<intptr_t>(to)
                            - (reinterpret_cast<intptr_t>(from) + 5);
        return delta >= INT32_MIN && delta <= INT32_MAX;
    }

    bool WriteJump(uint8_t* site, size_t length, const void* to, std::string& error)
    {
        if (length < 5)
        {
            error = "a rel32 jump needs at least 5 bytes";
            return false;
        }

        if (!InJumpRange(site, to))
        {
            error = std::format("0x{:016X} is out of rel32 range of the site at 0x{:016X}",
                                reinterpret_cast<uintptr_t>(to),
                                reinterpret_cast<uintptr_t>(site));
            return false;
        }

        uint8_t jump[5];
        const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(to)
                                                 - (reinterpret_cast<intptr_t>(site) + 5));
        jump[0] = 0xE9;                                 // jmp  rel32
        std::memcpy(jump + 1, &rel, sizeof(rel));

        DWORD old = 0;
        if (!::VirtualProtect(site, length, PAGE_EXECUTE_READWRITE, &old))
        {
            error = std::format("VirtualProtect on the patch site failed: {}", ::GetLastError());
            return false;
        }

        // Written in place, any length: the int3 over the leftovers first, then the jump.
        std::memset(site + sizeof(jump), 0xCC, length - sizeof(jump));
        std::memcpy(site, jump, sizeof(jump));

        DWORD ignored = 0;
        ::VirtualProtect(site, length, old, &ignored);
        ::FlushInstructionCache(::GetCurrentProcess(), site, length);
        return true;
    }

    const uint8_t* Rel32Target(const uint8_t* insn, size_t dispOffset, size_t insnLength)
    {
        int32_t displacement = 0;
        std::memcpy(&displacement, insn + dispOffset, sizeof(displacement));
        return insn + insnLength + displacement;
    }

    uint32_t ReadU32(const uint8_t* at)
    {
        uint32_t value = 0;
        std::memcpy(&value, at, sizeof(value));
        return value;
    }

    bool BytesEqual(const uint8_t* at, std::span<const uint8_t> expected)
    {
        return std::memcmp(at, expected.data(), expected.size()) == 0;
    }

    std::string HexBytes(const uint8_t* at, size_t length)
    {
        std::string out;
        for (size_t i = 0; i < length; ++i)
        {
            out += std::format("{}{:02X}", i ? " " : "", at[i]);
        }
        return out;
    }

    bool WriteBytes(uint8_t* site, std::span<const uint8_t> bytes, std::string& error)
    {
        DWORD old = 0;
        if (!::VirtualProtect(site, bytes.size(), PAGE_EXECUTE_READWRITE, &old))
        {
            error = std::format("VirtualProtect on the patch site failed: {}", ::GetLastError());
            return false;
        }

        std::memcpy(site, bytes.data(), bytes.size());

        DWORD ignored = 0;
        ::VirtualProtect(site, bytes.size(), old, &ignored);
        ::FlushInstructionCache(::GetCurrentProcess(), site, bytes.size());
        return true;
    }

    bool SwapPointer(void** slot, void* value, void*& previous, std::string& error)
    {
        DWORD old = 0;
        if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        {
            error = std::format("VirtualProtect on the pointer at 0x{:016X} failed: {}",
                                reinterpret_cast<uintptr_t>(slot), ::GetLastError());
            return false;
        }

        previous = *slot;
        *slot = value;

        DWORD ignored = 0;
        ::VirtualProtect(slot, sizeof(void*), old, &ignored);
        return true;
    }

    void** FindImportSlot(void* module, const char* dll, const char* function)
    {
        auto* base = static_cast<uint8_t*>(module);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        {
            return nullptr;
        }

        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const IMAGE_DATA_DIRECTORY& dir =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (nt->Signature != IMAGE_NT_SIGNATURE || dir.VirtualAddress == 0)
        {
            return nullptr;
        }

        for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
             desc->Name != 0; ++desc)
        {
            if (::_stricmp(reinterpret_cast<const char*>(base + desc->Name), dll) != 0)
            {
                continue;
            }

            // The name table (OriginalFirstThunk) still holds names after the loader has bound
            // the address table (FirstThunk); the two run in parallel.
            auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(
                base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
            auto* slots = reinterpret_cast<void**>(base + desc->FirstThunk);

            for (size_t i = 0; names[i].u1.AddressOfData != 0; ++i)
            {
                if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal))
                {
                    continue;
                }

                auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + names[i].u1.AddressOfData);
                if (std::string_view(reinterpret_cast<const char*>(byName->Name)) == function)
                {
                    return &slots[i];
                }
            }
        }

        return nullptr;
    }
}
