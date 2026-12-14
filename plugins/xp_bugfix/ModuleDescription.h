#pragma once
// ModuleDescription: puts the module's description back in the server's query reply. Not from
// xp_bugfix; 1.23 needed no fix. See ModuleDescription.cpp.
#include <Plugin.hpp>
#include <Logger.h>

namespace xpbugfix
{
    /// Copies the module's description into the server info the query reply is built from, each
    /// time a module loads.
    ///
    /// Returns false, having changed nothing, if the load or the reply is not as expected.
    bool InstallModuleDescription(nwn2::PluginHost host, Logger& logger);
}
