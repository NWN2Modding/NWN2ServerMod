#pragma once
// ScriptsRun: stops the engine recording every script name in CServerAIMaster::m_sScriptsRun.
// From Skywing's AuroraServerNWScript, not xp_bugfix. See ScriptsRun.cpp.
#include <Plugin.hpp>
#include <Logger.h>

namespace xpbugfix
{
    /// Replaces CNWVirtualMachineCommands::RunScriptCallback with an empty function.
    ///
    /// Returns false, having changed nothing, if the function or its vtable slot is not as expected.
    bool InstallDiscardScriptsRun(nwn2::PluginHost host, Logger& logger);

    /// The script that started most recently, or "". Always "" unless the fix above is installed.
    const char* LastScriptName() noexcept;

    /// Script starts since the last call.
    struct ScriptActivity
    {
        uint32_t started;
        uint32_t longestGapMs;     // the longest stretch with no script starting
        char after[33];            // the script that started before that stretch
    };
    ScriptActivity TakeScriptActivity() noexcept;
}
