#include "NWN2Mod.h"
#include "PEPattern.h"
#include <detours.h>
#include <cstring>
#include <iterator>
#include <cstdlib>
#include <new>
#include "Commands.h"
#include "FastModuleLoad.h"
#include "MasterServer.h"
#include "PlayerIdentity.h"

namespace
{
    // EE's password setters and getters only work once the server is up, so the ini passwords
    // were dropped and the admin window showed "0". Turn each check's je into a jmp.
    constexpr const char* kPasswordChecks[] = {
        // SetPlayerPassword, SetGameMasterPassword, SetServerAdminPassword
        "83 3E 04 74 0C 48 8B C8 E8 ?? ?? ?? ?? 33 DB EB ?? 48 8B D3 48 8D 8E 80 42 00 00",
        "83 3E 04 74 0C 48 8B C8 E8 ?? ?? ?? ?? 33 DB EB ?? 48 8D 8E 90 42 00 00",
        "83 3E 04 74 0C 48 8B C8 E8 ?? ?? ?? ?? 33 DB EB ?? 48 8D 8E A0 42 00 00",
        // GetPlayerPassword, GetGameMasterPassword, GetServerAdminPassword
        "83 3A 04 74 10 33 D2 E8 ?? ?? ?? ?? 48 8B C3 48 83 C4 30 5B C3 48 81 C2 80 42 00 00",
        "83 3A 04 74 10 33 D2 E8 ?? ?? ?? ?? 48 8B C3 48 83 C4 30 5B C3 48 81 C2 90 42 00 00",
        "83 3A 04 74 10 33 D2 E8 ?? ?? ?? ?? 48 8B C3 48 83 C4 30 5B C3 48 81 C2 A0 42 00 00",
    };

    // How far back from the match each setter starts.
    constexpr ptrdiff_t kSetterStart[] = { 0x29, 0x2C, 0x2C };
    constexpr const char* kPasswordNames[] = { "player", "DM", "admin" };

    // CExoString by value, which x64 passes as a pointer.
    using SetPasswordFunc = int(__fastcall*)(void* netLayer, char** password);
    SetPasswordFunc g_setPassword[3] = {};

    // The server's "DM Login Enabled" line is wrong now, so log what was set instead.
    template <int N>
    int __fastcall SetPasswordHook(void* netLayer, char** password)
    {
        bool set = password && *password && **password;
        NWN2Mod::Log("passwords: {} password {}.", kPasswordNames[N], set ? "set" : "empty");
        return g_setPassword[N](netLayer, password);
    }

    const SetPasswordFunc kPasswordHooks[] = { &SetPasswordHook<0>, &SetPasswordHook<1>, &SetPasswordHook<2> };

    void FixPasswordChecks()
    {
        int patched = 0;
        for (int i = 0; i < 6; ++i)
        {
            auto found = PEPattern::FindPatternUnique(L"NWN2Server64.exe", kPasswordChecks[i]);
            if (!found)
            {
                NWN2Mod::Log("passwords: pattern not found ({}); skipped.", found.error());
                continue;
            }

            auto* je = static_cast<uint8_t*>(*found) + 3;
            DWORD old;
            if (*je == 0x74 && ::VirtualProtect(je, 1, PAGE_EXECUTE_READWRITE, &old))
            {
                *je = 0xEB;
                ::VirtualProtect(je, 1, old, &old);
                ++patched;
            }

            if (i < 3)
            {
                g_setPassword[i] = reinterpret_cast<SetPasswordFunc>(static_cast<uint8_t*>(*found) - kSetterStart[i]);
                ::DetourTransactionBegin();
                ::DetourUpdateThread(::GetCurrentThread());
                ::DetourAttach(&(PVOID&)g_setPassword[i], reinterpret_cast<PVOID>(kPasswordHooks[i]));
                if (::DetourTransactionCommit() != NO_ERROR)
                {
                    g_setPassword[i] = nullptr;
                }
            }
        }
        NWN2Mod::Log("passwords: {} of 6 checks removed; ini and command-line passwords now apply at startup.", patched);
    }
}

std::unique_ptr<NWN2Mod> NWN2Mod::Current;

InitializeNetLayerFunc NWN2Mod::_InitializeNetLayer;
InitializeCommandsFunc NWN2Mod::_InitializeCommands;
SetBinaryDataFunc NWN2Mod::_SetBinaryData;
GetBinaryDataFunc NWN2Mod::_GetBinaryData;
RunScriptFunc NWN2Mod::_RunScript;
SendServerToPlayerChatMessageFunc NWN2Mod::_SendServerToPlayerChatMessage;
NWN2ChatHookFunc NWN2Mod::_ChatHook = nullptr;

std::expected<void, uint32_t> NWN2Mod::Initialize()
{
    _Logger = std::make_shared<Logger>(
        _Config.loader_log.transform([](auto v) { return::ToWString(v); }),
        _Config.std_log.value_or(true),
        _Config.debug_log.value_or(false));

    Log("*** Initializing NWN2 Hooks ***");

    // Before DoHooks: the server copies the module early in startup. A failure here is not fatal.
    if (_Config.fast_module_load.value_or(true))
    {
        nwn2mod::FastModuleLoad::Install(_Logger);
    }
    else
    {
        Log("fast_module_load is disabled; the server will copy the module into its working copy.");
    }

    // Only has to be in place before the first player connects, and a failure is not fatal.
    if (_Config.log_player_identities.value_or(true))
    {
        nwn2mod::PlayerIdentity::Install(_Logger);
    }

    // EE doesn't check in with the master server, so NWNScry never sees it, but it does answer the
    // master's queries, so an unlisted server has to ignore them. See MasterServer.h.
    nwn2mod::MasterServer::Install(_Logger, _Config, _ConfigPath);

    FixPasswordChecks();

    auto hooksResult = DoHooks();
    if (!hooksResult)
    {
        Log("Failed to hook functions: {}", hooksResult.error());

        return std::unexpected(ERROR_HOOK_NOT_INSTALLED);
    }

    // All hooks are attached at this point, so it's safe for plugins to start receiving calls.
    _PluginManager.LoadPlugins(HostAbi(), _Config.plugins.value_or(std::vector<std::string>{}));

    // Every plugin is loaded by this point, so it's safe for OnInitialize to look up any other
    // plugin regardless of load order.
    _PluginManager.InitializeAll(HostAbi());

    // After the plugins, so this wins over any plugin that sets its own.
    if (_Config.cpu && !_Config.cpu->empty())
    {
        DWORD_PTR mask = 0;
        for (int core : *_Config.cpu)
        {
            if (core >= 0 && core < 64)
            {
                mask |= DWORD_PTR(1) << core;
            }
        }

        DWORD_PTR processMask = 0, systemMask = 0;
        ::GetProcessAffinityMask(::GetCurrentProcess(), &processMask, &systemMask);
        if ((mask & systemMask) != mask || !::SetProcessAffinityMask(::GetCurrentProcess(), mask))
        {
            Log("cpu: can't use cores 0x{:X} on this machine (available 0x{:X}); leaving it as is.", mask, systemMask);
        }
        else
        {
            Log("cpu: cores 0x{:X}.", mask);
        }
    }

    Log("Initializing complete.");

    return {};
}

std::expected<void, uint32_t> NWN2Mod::Initialize(std::wstring_view configPath)
{
    auto configResult = Config::FromFile(configPath);
    if (!configResult)
    {
        // Can't log this error since we have no config loaded.
        return std::unexpected(ERROR_INVALID_PARAMETER);
    }

    auto config = *configResult;

    Current = std::make_unique<NWN2Mod>(config);
    Current->_ConfigPath = configPath;
    return Current->Initialize();
}
std::expected<void, std::string> NWN2Mod::DoHooks()
{
    struct Signature
    {
        const char *name;
        const char *pattern;
        void **target;
    };

    Signature signatures[] = {
    // This pattern matches this opcode pattern here:
    // 1407530f9 48 89 10        MOV        qword ptr [RAX],RDX
    // 1407530fc 48 89 50 08     MOV        qword ptr[RAX + 0x8], RDX
    // 140753100 49 8d 50 18     LEA        RDX, [R8 + 0x18]
    // 140753104 48 8b 02        MOV        RAX, qword ptr[RDX]
    // 140753107 48 8d 0d        LEA        this, [CNWVirtualMachineCommands::ExecuteComman
    // 22 7a 00 00
    // 14075310e 48 89 08        MOV        qword ptr[RAX], this = > CNWVirtualMachineCommand
    // 140753111 48 8b 02        MOV        RAX, qword ptr[RDX]
    // 140753114 48 8d 0d        LEA        this, [CNWVirtualMachineCommands::ExecuteComman
    // a5 7a 00 00
    // 14075311b 48 89 48 08     MOV        qword ptr[RAX + 0x8], this = > CNWVirtualMachineC
    // The idea is, this is a unique area of code where the entire m_pVirtualMachineCommands array is initialized. Finding this location
    // gives us access to ALOT of the virtual machine and functions in the NWN2Server64.exe. For one, the table is a pointer to every
    // script function that can be called, but it only gets initialized programmatically after the server is running.
    // This entire section of code has the function pointers, so we COULD read them all here, but that would be a lot of iterating for
    // little gain. Better to save it's pointer.
    // This sig is for the START of the function.
    { "InitializeCommands", "48 89 5C 24 20 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC B0 00 00 00 48 8B C1 33 C9 88 48 10 88 0D ?? ?? ?? ?? 88 0D ?? ?? ?? ??",
        (void**)&_InitializeCommands },

    // This is the byte pattern for the beginning of the CServerExoAppInternal::InitializeNetLayer. This is called
    // right after the InitializeCommands. So this is a safe place to read the m_pVirtualMachineCommands member with all the
    // functions in it.
    { "InitializeNetLayer", "48 89 5C 24 20 88 54 24 10 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC 00 01 00 00 33 C0 48 89 45 8F 89 45 97 41 B8 F9 01 00 00 48 8D 15 ?? ?? ?? ??",
        (void**)&_InitializeNetLayer },

    // This is the byte pattern for the beginning of the CCampaignDB::SetBinaryData. This is hooked so we can store
    // binary objects how we see fit and restore them.
    { "SetBinaryData", "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 41 56 41 57 48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 4D 8B E1 49 8B F8 48 8B F2 4C 8B E9 48 8D 4D ?? E8 ?? ?? ?? ??",
        (void**)&_SetBinaryData },

    // This is the byte pattern for the beginning of CCampaignDB::GetBinaryData. This is hooked so we can
    // observe (and eventually intercept) binary campaign object retrieval, the counterpart to SetBinaryData.
    //
    // This is the function's prologue (identical, aside from the wildcarded bytes noted below,
    // between the reference build and the current build):
    // 48 89 5C 24 10        MOV    [RSP+0x10], RBX
    // 4C 89 4C 24 20        MOV    [RSP+0x20], R9
    // 55                    PUSH   RBP
    // 56                    PUSH   RSI
    // 57                    PUSH   RDI
    // 41 54                 PUSH   R12
    // 41 55                 PUSH   R13
    // 41 56                 PUSH   R14
    // 41 57                 PUSH   R15
    // 48 8D 6C 24 90        LEA    RBP, [RSP-0x70]      (offset wildcarded)
    // 48 81 EC 70 01 00 00  SUB    RSP, 0x170            (immediate wildcarded)
    // 0F 29 B4 24 60 01 00 00  MOVAPS [RSP+0x160], XMM6  (offset wildcarded)
    // 4D 8B F9              MOV    R15, R9
    // 4D 8B E0              MOV    R12, R8
    // 4C 8B F2              MOV    R14, RDX
    // 48 8B F9              MOV    RDI, RCX
    // 49 8B D0              MOV    RDX, R8
    // 48 8D 4D A8           LEA    RCX, [RBP-0x58]       (offset wildcarded)
    // E8 ?? ?? ?? ??        CALL   CExoString copy ctor  (displacement wildcarded, target differs per build)
    //
    // The register shuffle (R15/R12/R14/RDI/RDX) is the parameter marshalling for the
    // (this, retval-shared_ptr, CExoString*, CExoString*, CExoString*) signature and is kept fixed since
    // it reflects the calling convention, not compiler-specific frame layout.
    { "GetBinaryData", "48 89 5C 24 10 4C 89 4C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 0F 29 B4 24 ?? ?? ?? ?? 4D 8B F9 4D 8B E0 4C 8B F2 48 8B F9 49 8B D0 48 8D 4D ?? E8 ?? ?? ?? ??",
        (void**)&_GetBinaryData },

    // This is the byte pattern for CVirtualMachine::RunScript(CExoString*, unsigned long, int,
    // PARAMTER_VALIDATION) - the 4-argument convenience overload that always runs against the
    // global g_pVirtualMachine (rather than a caller-supplied CVirtualMachine*, and with no extra
    // script parameters). It is a thin wrapper that just forwards to the real worker function:
    //
    // 48 83 EC 48              SUB    RSP,0x48
    // 33 C0                    XOR    EAX,EAX
    // 48 89 44 24 38           MOV    [RSP+0x38],RAX      ; zero the temp (empty) parameter array
    // 48 89 44 24 30           MOV    [RSP+0x30],RAX
    // 8B 44 24 70              MOV    EAX,[RSP+0x70]      ; reload this function's own 5th (stack) arg
    // 89 44 24 28              MOV    [RSP+0x28],EAX      ; ...onto the worker's 5th arg slot
    // 44 89 4C 24 20           MOV    [RSP+0x20],R9D      ; this function's own 4th arg (register)...
    // 4C 8D 4C 24 30           LEA    R9,[RSP+0x30]       ; ...goes to the worker's 4th arg slot, so R9 is now free to hold &tempArray
    // 48 8B 0D ?? ?? ?? ??     MOV    RCX,[g_pVirtualMachine]  (RIP-relative; displacement wildcarded, shifts between builds)
    // E8 ?? ?? ?? ??           CALL   RunScript worker         (displacement wildcarded, target differs per build)
    //
    // The function's first parameter is a dead "this" slot: it's clobbered by the MOV RCX,
    // [g_pVirtualMachine] above before ever being read, which is how a plain, non-member call
    // into it is possible at all.
    { "RunScript", "48 83 EC 48 33 C0 48 89 44 24 38 48 89 44 24 30 8B 44 24 70 89 44 24 28 44 89 4C 24 20 4C 8D 4C 24 30 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 90 48 83 C4 48 C3",
        (void**)&_RunScript },

    // This is the byte pattern for the beginning of CNWSMessage::SendServerToPlayerChatMessage -
    // the dispatcher player chat (Talk/Shout/Whisper/Tell/Party and their DM variants) and server
    // tells go through on their way to clients, which is what makes it the place to intercept chat
    // for the host API's RegisterChatHook.
    //
    // 48 8B C4                 MOV    RAX,RSP
    // 48 89 58 18              MOV    [RAX+0x18],RBX
    // 88 50 10                 MOV    byte ptr [RAX+0x10],DL    ; nChatMessageType (2nd arg)
    // 48 89 48 08              MOV    [RAX+0x8],RCX             ; this (1st arg)
    // 55 56 57 41 54 41 55 41 56 41 57   PUSH RBP/RSI/RDI/R12/R13/R14/R15
    // 48 8D 68 ??              LEA    RBP,[RAX-0x3F]            (offset wildcarded)
    // 48 81 EC ?? ?? ?? ??     SUB    RSP,0xA0                  (immediate wildcarded)
    // 0F 29 70 ??              MOVAPS [RAX-0x48],XMM6           (offset wildcarded)
    // 0F 29 78 ??              MOVAPS [RAX-0x58],XMM7           (offset wildcarded)
    // 4D 8B E1                 MOV    R12,R9                    ; sSpeakerMessage (4th arg)
    // 41 8B F0                 MOV    ESI,R8D                   ; oidSpeaker (3rd arg)
    // 0F B6 DA                 MOVZX  EBX,DL
    // 4C 8B F9                 MOV    R15,RCX
    // BF 01 00 00 00           MOV    EDI,0x1
    // 48 8B 0D ?? ?? ?? ??     MOV    RCX,[g_pAppManager]       (RIP-relative; displacement wildcarded)
    { "SendServerToPlayerChatMessage", "48 8B C4 48 89 58 18 88 50 10 48 89 48 08 55 56 57 41 54 41 55 41 56 41 57 48 8D 68 ?? 48 81 EC ?? ?? ?? ?? 0F 29 70 ?? 0F 29 78 ?? 4D 8B E1 41 8B F0 0F B6 DA 4C 8B F9 BF 01 00 00 00 48 8B 0D ?? ?? ?? ??",
        (void**)&_SendServerToPlayerChatMessage },
    };

    for (size_t i = 0; i < std::size(signatures); ++i)
    {
        auto address = PEPattern::FindPatternUnique(L"NWN2Server64.exe", signatures[i].pattern);
        if (!address)
        {
            return std::unexpected(std::format("Failed to find {}: {}", signatures[i].name, address.error()));
        }

        // Sanity check. Every one of these anchors on a prologue beginning 0x48, a REX.W prefix.
        uint8_t *pBuffer = (uint8_t *)address.value();
        if (pBuffer[0] != 0x48)
        {
            return std::unexpected(std::format("Found invalid address for {}: 0x{:016X} Data:0x{:02X}", signatures[i].name, (uint64_t)pBuffer, *pBuffer));
        }

        *signatures[i].target = address.value();
    }

    // g_pVirtualMachine is a global rather than a function, so it needs its own handling.
    auto virtualMachine = FindVirtualMachineWrite();
    if (!virtualMachine)
    {
        return std::unexpected(std::format("Failed to find g_pVirtualMachine: {}", virtualMachine.error()));
    }

    // Should be initialized to 0x0000000000000000
    if (*((uintptr_t*)virtualMachine.value()) != 0x0000000000000000)
    {
        return std::unexpected(std::format("Found invalid address for g_pVirtualMachine: 0x{:016X} Data:0x{:016X}", ((uint64_t)virtualMachine.value()), *((uint64_t*)virtualMachine.value())));
    }

    _VirtualMachine = virtualMachine.value(); // This is the address of the global. We'll fix it to the value of the global later. It lasts until server shutdown.

    // Populate the static variables with the hex addresses you found
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    DetourAttach(&(PVOID&)_InitializeNetLayer, &HookInitializeNetLayer);
    DetourAttach(&(PVOID&)_InitializeCommands, &HookInitializeCommands);
    DetourAttach(&(PVOID&)_SetBinaryData, &HookSetBinaryData);
    DetourAttach(&(PVOID&)_GetBinaryData, &HookGetBinaryData);
    DetourAttach(&(PVOID&)_SendServerToPlayerChatMessage, &HookSendServerToPlayerChatMessage);

    LONG error = DetourTransactionCommit();
    if (error != NO_ERROR)
    {
        // Return the error state if Detours fails
        return std::unexpected(std::format("Detours failed to attach. Error code: {}", error));
    }

    return {};
}

void __cdecl NWN2Mod::NWNXSetString(const char* plugin, const char* function, const char* param1, int param2, const char* value)
{
    NWN2Plugin* target = Current->_PluginManager.FindById(plugin);
    if (!NWN2_HAS_FIELD(target, OnNWNXSetString) || !target->OnNWNXSetString)
    {
        NWN2Mod::Log("NWNXSetString: no plugin registered for '{}', or it does not handle this call.", plugin);
        return;
    }

    target->OnNWNXSetString(target->self, function, param1, param2, value);
}

void __cdecl NWN2Mod::NWNXSetInt(const char* plugin, const char* function, const char* param1, int param2, int value)
{
    NWN2Plugin* target = Current->_PluginManager.FindById(plugin);
    if (!NWN2_HAS_FIELD(target, OnNWNXSetInt) || !target->OnNWNXSetInt)
    {
        NWN2Mod::Log("NWNXSetInt: no plugin registered for '{}', or it does not handle this call.", plugin);
        return;
    }

    target->OnNWNXSetInt(target->self, function, param1, param2, value);
}

void __cdecl NWN2Mod::NWNXSetFloat(const char* plugin, const char* function, const char* param1, int param2, float value)
{
    NWN2Plugin* target = Current->_PluginManager.FindById(plugin);
    if (!NWN2_HAS_FIELD(target, OnNWNXSetFloat) || !target->OnNWNXSetFloat)
    {
        NWN2Mod::Log("NWNXSetFloat: no plugin registered for '{}', or it does not handle this call.", plugin);
        return;
    }

    target->OnNWNXSetFloat(target->self, function, param1, param2, value);
}

namespace
{
    /// The loader's side of NWN2StringSink, handed to a plugin's OnNWNXGetString. The std::string
    /// backing it lives entirely in this DLL; the plugin only ever sees the three function pointers,
    /// so no STL type crosses the boundary.
    class StringSink
    {
    public:
        StringSink()
        {
            _abi.structSize = sizeof(_abi);
            _abi.self = this;
            _abi.Allocate = &AllocateThunk;
            _abi.Set = &SetThunk;
            _abi.Clear = &ClearThunk;
        }

        // _abi.self points at this object, so a copy would hand out a stale pointer.
        StringSink(const StringSink&) = delete;
        StringSink& operator=(const StringSink&) = delete;

        NWN2StringSink* Abi() { return &_abi; }

        void Clear()
        {
            _value.clear();
            _handled = false;
        }

        bool Handled() const { return _handled; }
        const char* CStr() const { return _value.c_str(); }

    private:
        // The thunks are noexcept for the same reason the plugin side's are: an exception must not
        // unwind through another compiler's frames. A failed allocation reports "no value".
        static char* NWN2_CALL AllocateThunk(void* self, size_t length) noexcept
        {
            auto* sink = static_cast<StringSink*>(self);
            try
            {
                sink->_value.assign(length, '\0');
                sink->_handled = true;

                return sink->_value.data();
            }
            catch (...)
            {
                sink->Clear();
                return nullptr;
            }
        }

        static void NWN2_CALL SetThunk(void* self, const char* value) noexcept
        {
            auto* sink = static_cast<StringSink*>(self);
            try
            {
                sink->_value = value ? value : "";
                sink->_handled = true;
            }
            catch (...)
            {
                sink->Clear();
            }
        }

        static void NWN2_CALL ClearThunk(void* self) noexcept
        {
            static_cast<StringSink*>(self)->Clear();
        }

        NWN2StringSink _abi{};
        std::string _value;
        bool _handled = false;
    };
}

const char *__cdecl NWN2Mod::NWNXGetString(const char* plugin, const char* function, const char* param1, int param2)
{
    // Note: The returned string is NOT manipulated in any way from NWN2Server64. Therefore we can reuse a single
    // static result across calls; its backing buffer just needs to outlive this function, not this specific call.
    static StringSink result;
    result.Clear();

    // The loader answers for its own reserved class before the plugins are consulted, so a
    // script can read what PlayerIdentity recorded without a plugin in the middle. Query
    // returns nullptr for any function that is not one of ours, and a plugin is free to claim
    // the name otherwise.
    if (plugin && std::strcmp(plugin, "NWN2MOD") == 0)
    {
        if (const char* answer = nwn2mod::PlayerIdentity::Query(function, param1))
        {
            return answer;
        }
    }

    NWN2Plugin* target = Current->_PluginManager.FindById(plugin);
    if (NWN2_HAS_FIELD(target, OnNWNXGetString) && target->OnNWNXGetString)
    {
        target->OnNWNXGetString(target->self, function, param1, param2, result.Abi());
    }

    if (result.Handled())
    {
        return result.CStr();
    }

    NWN2Mod::Log("NWNXGetString: no plugin registered for '{}', or it had no value.", plugin);
    return "";
}

int __cdecl NWN2Mod::NWNXGetInt(const char* plugin, const char* function, const char* param1, int param2)
{
    int value = 0;
    NWN2Plugin* target = Current->_PluginManager.FindById(plugin);
    if (NWN2_HAS_FIELD(target, OnNWNXGetInt) && target->OnNWNXGetInt
        && target->OnNWNXGetInt(target->self, function, param1, param2, &value))
    {
        return value;
    }

    NWN2Mod::Log("NWNXGetInt: no plugin registered for '{}', or it had no value.", plugin);
    return 0;
}

float __cdecl NWN2Mod::NWNXGetFloat(const char* plugin, const char* function, const char* param1, int param2)
{
    float value = 0.0f;
    NWN2Plugin* target = Current->_PluginManager.FindById(plugin);
    if (NWN2_HAS_FIELD(target, OnNWNXGetFloat) && target->OnNWNXGetFloat
        && target->OnNWNXGetFloat(target->self, function, param1, param2, &value))
    {
        return value;
    }

    NWN2Mod::Log("NWNXGetFloat: no plugin registered for '{}', or it had no value.", plugin);
    return 0.0f;
}

void __fastcall NWN2Mod::HookInitializeNetLayer(void* pThis, bool param)
{
    NWN2Mod::Log("InitializeNetLayer called.");

    // Here it's safe to initialize all the modules where they can read the commands
    Current->FinishInitialization();

    _InitializeNetLayer(pThis, param);
}

void __fastcall NWN2Mod::HookInitializeCommands(void* pThis)
{
    NWN2Mod::Log("InitializeCommands called.");

    // Save off "this" as it's a global variable we can use to access the commands later.
    NWN2Mod::Current->_NWVirtualMachineCommands = (CNWVirtualMachineCommands *)pThis;

    _InitializeCommands(pThis);
}

bool __fastcall NWN2Mod::HookSetBinaryData(
    void* pThisCampaignDB,
    CExoString* pCampNameExoStr,
    CExoString* pVarNameExoStr,
    CExoString* pPlayerExoStr,
    DataBlock* pDataBlock,
    uint16_t varType)
{
    NWN2Mod::Log("SetBinaryData called.");

    // The campaign name is the plugin selector: StoreCampaignObject("MyPlugin", varName, obj,
    // player) routes straight to the plugin whose GetPluginId() is "MyPlugin". CExoString's
    // buffer is null-terminated, so it can be handed to the plugin as-is.
    //
    // Never call through to the real SetBinaryData: that would write into NWN2Server's own
    // campaign DB cache (and eventually its SQLite file), which we don't want under any
    // circumstances. The plugin's own return value becomes StoreCampaignObject's result to the
    // calling script, so it's fully in charge of that; an unclaimed campaign name reports false,
    // since nothing stored anything.
    //
    // varType is part of the real SetBinaryData's signature (kept here so this hook's own ABI
    // matches what the engine calls), but it's dead at every known call site, so it's not
    // forwarded to the plugin to avoid representing it as meaningful data.
    NWN2Plugin* plugin = Current->_PluginManager.FindById(pCampNameExoStr->m_sString);
    if (!NWN2_HAS_FIELD(plugin, OnSetBinaryData) || !plugin->OnSetBinaryData)
    {
        return false;
    }

    return plugin->OnSetBinaryData(plugin->self, pVarNameExoStr->m_sString, pPlayerExoStr->m_sString,
        pDataBlock->m_data, (size_t)pDataBlock->m_used);
}

namespace
{
    /// The loader's side of NWN2BinarySink, handed to a plugin's OnGetBinaryData. Owns the
    /// DataBlock the plugin allocates into, if it allocates one.
    ///
    /// Allocating builds a std::shared_ptr<DataBlock> control block with std::make_shared, compiled
    /// entirely in this DLL, which HookGetBinaryData then hands to the engine through pRetVal. The
    /// real CCampaignDB::GetBinaryData builds its return value the same way, and DataBlock matches
    /// how it allocates too.
    class BinarySink
    {
    public:
        BinarySink()
        {
            _abi.structSize = sizeof(_abi);
            _abi.self = this;
            _abi.Allocate = &AllocateThunk;
            _abi.Clear = &ClearThunk;
        }

        // _abi.self points at this object, so a copy would hand out a stale pointer.
        BinarySink(const BinarySink&) = delete;
        BinarySink& operator=(const BinarySink&) = delete;

        NWN2BinarySink* Abi() { return &_abi; }

        bool Handled() const { return (bool)_block; }
        std::shared_ptr<DataBlock> Take() { return std::move(_block); }

    private:
        static uint8_t* NWN2_CALL AllocateThunk(void* self, size_t size) noexcept
        {
            auto* sink = static_cast<BinarySink*>(self);
            try
            {
                auto block = std::make_shared<DataBlock>();
                block->m_data = size ? static_cast<uint8_t*>(std::malloc(size)) : nullptr;
                if (size && !block->m_data)
                {
                    // Report "no data" rather than handing the engine a block claiming size bytes
                    // at a null pointer.
                    return nullptr;
                }

                block->m_used = size;
                block->m_allocated = size;
                block->m_owning = true;
                sink->_block = std::move(block);

                return sink->_block->m_data;
            }
            catch (...)
            {
                sink->_block.reset();
                return nullptr;
            }
        }

        static void NWN2_CALL ClearThunk(void* self) noexcept
        {
            static_cast<BinarySink*>(self)->_block.reset();
        }

        NWN2BinarySink _abi{};
        std::shared_ptr<DataBlock> _block;
    };
}

DataBlockPtr* __fastcall NWN2Mod::HookGetBinaryData(
    void* pThisCampaignDB,
    DataBlockPtr* pRetVal,
    CExoString* pCampNameExoStr,
    CExoString* pVarNameExoStr,
    CExoString* pPlayerExoStr)
{
    NWN2Mod::Log("GetBinaryData called.");

    // The campaign name is the plugin selector, same as HookSetBinaryData.
    NWN2Plugin* plugin = Current->_PluginManager.FindById(pCampNameExoStr->m_sString);
    if (NWN2_HAS_FIELD(plugin, OnGetBinaryData) && plugin->OnGetBinaryData)
    {
        BinarySink result;
        plugin->OnGetBinaryData(plugin->self, pVarNameExoStr->m_sString, pPlayerExoStr->m_sString, result.Abi());

        if (result.Handled())
        {
            // DataBlockPtr mirrors std::shared_ptr<DataBlock>'s layout exactly, so constructing
            // the real shared_ptr directly into the caller-supplied storage at pRetVal is exactly
            // what the compiler-generated hidden-return-value thunk would do for a genuine
            // std::shared_ptr<DataBlock> return value.
            new (pRetVal) std::shared_ptr<DataBlock>(result.Take());

            return pRetVal;
        }
    }

    // Never call through to the real GetBinaryData: on a cache miss it would load from
    // NWN2Server's own SQLite-backed campaign DB, which we don't want under any circumstances -
    // claimed by a plugin or not. Hand back an empty (null) shared_ptr instead; this is always
    // safe regardless of shared_ptr ABI, since a null shared_ptr never touches its control block.
    pRetVal->m_pDataBlock = nullptr;
    pRetVal->m_pRefCount = nullptr;

    return pRetVal;
}

std::expected<void*, std::string> NWN2Mod::FindVirtualMachineWrite()
{
    // This is the byte pattern for the section of StartServices that writes the g_pVirtualMachine global. The pattern
    // ends at the TEST preceding that write, as the instructions between there and the write differ between builds.
    // Extending the pattern past this point will break the match.

    std::string pattern = "41 B8 32 12 00 00 48 8D 15 ?? ?? ?? ?? B9 08 05 00 00 FF 15 ?? ?? ?? ?? 48 89 85 ?? ?? ?? ?? 48 85 C0";

    auto result = PEPattern::FindPattern(L"NWN2Server64.exe", pattern);
    if (!result)
    {
        return std::unexpected(result.error());
    }

    uint8_t* anchor = (uint8_t*)result.value();

    // The write itself is "48 89 05 <disp32>" (MOV [rip+disp32], RAX). We scan forward for that opcode rather than
    // stepping a fixed distance from the anchor, as the distance shifts between builds. It is the only occurrence
    // within the search window, so there is no risk of landing on the wrong instruction.
    constexpr uint8_t STORE_OPCODE[] = { 0x48, 0x89, 0x05 };
    constexpr size_t  STORE_LENGTH   = 7;     // opcode (3) + disp32 (4)
    constexpr size_t  SEARCH_LIMIT   = 0x50;

    size_t storeOffset = 0;
    for (; storeOffset < SEARCH_LIMIT; ++storeOffset)
    {
        if (std::memcmp(anchor + storeOffset, STORE_OPCODE, sizeof(STORE_OPCODE)) == 0)
        {
            break;
        }
    }

    if (storeOffset >= SEARCH_LIMIT)
    {
        return std::unexpected(std::format("Found g_pVirtualMachine anchor at 0x{:016X}, but no write instruction within 0x{:X} bytes", (uint64_t)anchor, SEARCH_LIMIT));
    }

    auto absoluteAddress = ExtractRipRelativeAddress((uintptr_t)(anchor + storeOffset), 0, 3, STORE_LENGTH);

    return (void *)absoluteAddress;
}

uintptr_t  NWN2Mod::ExtractRipRelativeAddress(uintptr_t functionAddress,
    size_t instructionOffset,
    size_t displacementOffset,
    size_t instructionLength)
{
    // 1. Calculate the absolute address of the *next* instruction (the RIP base used by the CPU)
    uintptr_t nextInstructionRIP = functionAddress + instructionOffset + instructionLength;

    // 2. Read the 4-byte signed displacement offset from the function memory space
    int32_t relativeDisplacement = 0;
    std::memcpy(&relativeDisplacement, reinterpret_cast<void*>(functionAddress + displacementOffset), sizeof(int32_t));

    // 3. The absolute address is Next RIP + Signed Displacement
    return nextInstructionRIP + relativeDisplacement;
}

void NWN2Mod::MapNWNXFunctions()
{
    struct Func
    {
        size_t functionId;
        size_t instructionOffset;
        size_t displacementOffset;
        size_t opcodeSize;
        void *function;
    };

    Func funcs[] = {
        { Commands::COMMAND_NWNXSETSTRING,  0x3AC,  0x3AF,  7,  (void*)&NWN2Mod::NWNXSetString },
        { Commands::COMMAND_NWNXSETINT,     0x305,  0x308,  7,  (void*)&NWN2Mod::NWNXSetInt },
        { Commands::COMMAND_NWNXSETFLOAT,   0x305,  0x308,  7,  (void*)&NWN2Mod::NWNXSetFloat },
        { Commands::COMMAND_NWNXGETSTRING,  0x2C0,  0x2C3,  7,  (void*)&NWN2Mod::NWNXGetString },
        { Commands::COMMAND_NWNXGETINT,     0x2B8,  0x2BB,  7,  (void*)&NWN2Mod::NWNXGetInt },
        { Commands::COMMAND_NWNXGETFLOAT,   0x2B8,  0x2BB,  7,  (void*)&NWN2Mod::NWNXGetFloat },
    };

    for (size_t i = 0; i < 6; ++i)
    {
        auto functionAddress = (uintptr_t)_NWVirtualMachineCommands->m_pVirtualMachineCommands[funcs[i].functionId];

        // Distance calculations from function start (0x1407bbda0) to opcode locations
        uintptr_t hookAddress = ExtractRipRelativeAddress(
            functionAddress,
            funcs[i].instructionOffset, // 1407bc14c - 1407bbda0
            funcs[i].displacementOffset,// 1407bc14f - 1407bbda0
            funcs[i].opcodeSize
        );

        void** ppHookAddress = reinterpret_cast<void**>(hookAddress);


        if (((uintptr_t)*ppHookAddress) != 0)
        {
            _Logger->log("Invalid address found.");
        }
        else
        {
            *ppHookAddress = funcs[i].function;
        }
    }
}
void NWN2Mod::FinishInitialization()
{
    MapNWNXFunctions();

    // Fixup Virtual Machine
    _VirtualMachine = *((void **)_VirtualMachine);
}

bool NWN2Mod::RunScript(const char* script, uint32_t objectId) const
{
    if (!script || !*script || !_VirtualMachine)
    {
        return false;
    }

    // CVirtualMachine::RunScript's operator= call only ever reads m_sString (to strlen() and copy
    // it) - it never reads or writes m_nBufferLength, so leaving it at 0 here is safe.
    CExoString scriptName{ const_cast<char*>(script), 0 };

    // The fourth argument is the engine's "this objectId is real" flag, not a spare. The 4-arg
    // RunScript forwards straight to the 5-arg one, passing this through as the flag beside an
    // empty parameter array - and the engine's own callers set it to 1 when they have an object
    // and 0 only when they are passing OBJECT_INVALID.
    //
    // Passing 0 here meant objectId was ignored and OBJECT_SELF came out as OBJECT_INVALID in
    // every script a plugin ran.
    return _RunScript(nullptr, &scriptName, objectId, 1, 0) != 0;
}

NWN2ChatHookFunc NWN2Mod::RegisterChatHook(NWN2ChatHookFunc hook)
{
    NWN2ChatHookFunc previous = _ChatHook;
    _ChatHook = hook;
    return previous;
}

uint32_t NWN2Mod::GetCallingObject() const
{
    // Null until HookInitializeCommands has run. m_bValidObjectRunScript is the engine's own
    // flag for whether m_oidObjectRunScript currently means anything.
    if (!_NWVirtualMachineCommands || !_NWVirtualMachineCommands->m_bValidObjectRunScript)
    {
        return NWN2_OBJECT_INVALID;
    }

    return _NWVirtualMachineCommands->m_oidObjectRunScript;
}

NWN2Plugin* NWN2_CALL NWN2Mod::HostGetPlugin(void* self, const char* id) noexcept
{
    return static_cast<NWN2Mod*>(self)->GetPlugin(id);
}

NWN2Result NWN2_CALL NWN2Mod::HostRunScript(void* self, const char* script, uint32_t objectId) noexcept
{
    if (!script || !*script)
    {
        return NWN2Result{ NWN2_E_BAD_ARGUMENT, "no script name was given" };
    }

    if (!static_cast<NWN2Mod*>(self)->RunScript(script, objectId))
    {
        // The engine reports one failure for everything, so this can't say which it was: a missing
        // .ncs, one that won't compile, or a script VM that isn't up yet.
        return NWN2Result{ NWN2_E_NOT_FOUND, "the script did not run" };
    }

    return NWN2Result{ 0, nullptr };
}

NWN2ChatHookFunc NWN2_CALL NWN2Mod::HostRegisterChatHook(void* self, NWN2ChatHookFunc hook) noexcept
{
    return static_cast<NWN2Mod*>(self)->RegisterChatHook(hook);
}

void* NWN2_CALL NWN2Mod::HostQueryService(void* self, const char* versionedName) noexcept
{
    if (versionedName && std::strcmp(versionedName, NWN2AddressService::kName) == 0)
    {
        return &static_cast<NWN2Mod*>(self)->_AddressService;
    }

    NWN2Mod::Log("QueryService: this loader has no service named '{}'.", versionedName ? versionedName : "");

    return nullptr;
}

void* NWN2_CALL NWN2Mod::AddressFindUnique(void*, const char* pattern, NWN2Result* outError) noexcept
{
    if (!pattern || !*pattern)
    {
        if (outError) { *outError = NWN2Result{ NWN2_E_BAD_ARGUMENT, "no pattern was given" }; }

        return nullptr;
    }

    auto result = PEPattern::FindPatternUnique(L"NWN2Server64.exe", pattern);
    if (!result)
    {
        // The ABI says a message is owned by the callee and valid until its next call, so the
        // last one is kept alive here rather than handed back as a dangling temporary.
        static std::string lastError;
        lastError = result.error();

        if (outError) { *outError = NWN2Result{ NWN2_E_NOT_FOUND, lastError.c_str() }; }

        return nullptr;
    }

    if (outError) { *outError = NWN2Result{ 0, nullptr }; }

    return result.value();
}

uint32_t NWN2_CALL NWN2Mod::HostGetCallingObject(void* self) noexcept
{
    return static_cast<NWN2Mod*>(self)->GetCallingObject();
}

int __fastcall NWN2Mod::HookSendServerToPlayerChatMessage(
    void* pThis,
    uint8_t nChatMessageType,
    uint32_t oidSpeaker,
    CExoString* sSpeakerMessage,
    uint32_t nTellPlayerId,
    void* pPlayerList,
    CExoString* extraMessage,
    bool bTriggerEvent)
{
    // A registered hook fully owns the decision to suppress; if it declines (or none is
    // registered), fall through to the real function untouched - every parameter, including the
    // ones no plugin ever sees, is forwarded exactly as NWN2 passed it in. Suppressing also means
    // bTriggerEvent never runs, so the module's OnChat event does not fire either.
    if (_ChatHook && _ChatHook(nChatMessageType, oidSpeaker, sSpeakerMessage->m_sString, nTellPlayerId))
    {
        return 1;
    }

    return _SendServerToPlayerChatMessage(pThis, nChatMessageType, oidSpeaker, sSpeakerMessage,
        nTellPlayerId, pPlayerList, extraMessage, bTriggerEvent);
}

