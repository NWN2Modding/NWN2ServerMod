// ScriptsRun, from Skywing's AuroraServerNWScript (ServerNWScriptPlugin::PatchCmdImplementer).
//
// Stock, RunScriptCallback appends every script name to CServerAIMaster::m_sScriptsRun, a debug
// string read only by a debug-gated feedback message. It is cleared only before AIUpdate in an
// active area, so with no players on it grows without limit, and each append copies the whole
// string. AuroraServerNWScript replaces the callback with an empty one; srv1 runs it.
//
// Upstream copies the vtable and swaps the object's vtable pointer. Here the one slot is replaced
// in place: the command implementer is the only object with this vtable, and nothing calls the
// function directly.
//
//   75E390  CNWVirtualMachineCommands::RunScriptCallback (nwn2server64.exe 1.0.23.2136)
//   75E475  lea r9, [rsi+48h] ; mov rcx, [r9]    ; m_sScriptsRun, before the Insert
//   15319F8 its vtable slot (slot 3), in .rdata
#include "ScriptsRun.h"
#include "CodePatch.h"
#include "ShutdownReport.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstring>
#include <string>

namespace xpbugfix
{
    namespace
    {
        // The prologue, then the AI master ([[[g_pAppManager]+8]+8]+disp32).
        constexpr const char* kCallbackPattern =
            "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 40 48 8B FA 48 8B 05 ?? ?? ?? ?? "
            "48 8B 48 08 48 8B 41 08 48 8B B0 ?? ?? ?? ?? 48 8B 0D";

        constexpr size_t kAppendOffset = 0xE5;
        constexpr uint8_t kAppendBytes[] = { 0x4C, 0x8D, 0x4E, 0x48, 0x49, 0x8B, 0x09 };

        uint64_t g_discarded = 0;
        Logger* g_logger = nullptr;

        // The callback still sees every script start, so the name and time are kept for the
        // other fixes' diagnostics. All on the main thread.
        struct ExoString
        {
            const char* text;       // null when empty
            uint32_t bufferLength;
        };

        char g_last[33] = "";       // the script that started most recently
        uint64_t g_lastStart = 0;   // its GetTickCount64, 0 if none since the last Take
        ScriptActivity g_activity{};

        void CopyName(char (&to)[33], const char* from)
        {
            size_t i = 0;
            for (; from && i < sizeof(to) - 1 && from[i] != '\0'; ++i)
            {
                to[i] = from[i];
            }
            to[i] = '\0';
        }

        void DiscardScriptName(void* /*self*/, const ExoString* name) noexcept
        {
            ++g_discarded;

            const uint64_t now = ::GetTickCount64();
            if (g_lastStart != 0 && now - g_lastStart > g_activity.longestGapMs)
            {
                g_activity.longestGapMs = static_cast<uint32_t>(now - g_lastStart);
                CopyName(g_activity.after, g_last);
            }
            g_lastStart = now;
            ++g_activity.started;
            CopyName(g_last, name ? name->text : nullptr);
        }

        void LogTotals() noexcept
        {
            try
            {
                (*g_logger)("discard_scripts_run, since start: {} script names not recorded", g_discarded);
            }
            catch (...)
            {
            }
        }

        /// The one pointer to `function` in the module's read-only data, or null if there is not
        /// exactly one.
        void** FindVtableSlot(const uint8_t* function)
        {
            HMODULE module = nullptr;
            if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                      GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      reinterpret_cast<LPCWSTR>(function), &module))
            {
                return nullptr;
            }

            auto* base = reinterpret_cast<uint8_t*>(module);
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
                base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
            const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);

            void** found = nullptr;
            int count = 0;
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
            {
                const DWORD c = section->Characteristics;
                if (!(c & IMAGE_SCN_CNT_INITIALIZED_DATA) || (c & IMAGE_SCN_MEM_EXECUTE) ||
                    (c & IMAGE_SCN_MEM_WRITE))
                {
                    continue;
                }

                auto* begin = reinterpret_cast<void**>(base + section->VirtualAddress);
                const size_t slots = section->Misc.VirtualSize / sizeof(void*);
                for (size_t s = 0; s < slots; ++s)
                {
                    if (begin[s] == function)
                    {
                        found = begin + s;
                        ++count;
                    }
                }
            }
            return count == 1 ? found : nullptr;
        }
    }

    const char* LastScriptName() noexcept
    {
        return g_last;
    }

    ScriptActivity TakeScriptActivity() noexcept
    {
        if (g_lastStart != 0)
        {
            const uint64_t tail = ::GetTickCount64() - g_lastStart;
            if (tail > g_activity.longestGapMs)
            {
                g_activity.longestGapMs = static_cast<uint32_t>(tail);
                CopyName(g_activity.after, g_last);
            }
        }

        const ScriptActivity taken = g_activity;
        g_activity = {};
        g_lastStart = 0;
        return taken;
    }

    bool InstallDiscardScriptsRun(nwn2::PluginHost host, Logger& logger)
    {
        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return false;
        }

        NWN2Result error{};
        auto* callback = static_cast<uint8_t*>(
            addresses->FindUnique(addresses->self, kCallbackPattern, &error));
        if (!callback)
        {
            logger(Logger::Level::Error, "could not find RunScriptCallback: {}. Script names are "
                   "still recorded, as stock.", error.message ? error.message : "no match");
            return false;
        }
        if (!BytesEqual(callback + kAppendOffset, kAppendBytes))
        {
            logger(Logger::Level::Error, "RunScriptCallback at 0x{:016X} does not append to "
                   "m_sScriptsRun where expected. Script names are still recorded, as stock.",
                   reinterpret_cast<uintptr_t>(callback));
            return false;
        }

        void** slot = FindVtableSlot(callback);
        if (!slot)
        {
            logger(Logger::Level::Error, "RunScriptCallback at 0x{:016X} is not in exactly one "
                   "vtable slot. Script names are still recorded, as stock.",
                   reinterpret_cast<uintptr_t>(callback));
            return false;
        }

        g_logger = &logger;
        void* previous = nullptr;
        std::string why;
        if (!SwapPointer(slot, reinterpret_cast<void*>(&DiscardScriptName), previous, why))
        {
            logger(Logger::Level::Error, "could not replace RunScriptCallback: {}. Script names "
                   "are still recorded, as stock.", why);
            return false;
        }

        AddShutdownTotals(&LogTotals);
        logger("discard_scripts_run installed: RunScriptCallback 0x{:016X}, vtable slot 0x{:016X}.",
               reinterpret_cast<uintptr_t>(callback), reinterpret_cast<uintptr_t>(slot));
        return true;
    }
}
