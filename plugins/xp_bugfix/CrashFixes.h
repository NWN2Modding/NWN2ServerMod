#pragma once
// CrashFixes: upstream xp_bugfix's NullDerefCrash guards, ported to the 64-bit NWN2:EE server one
// at a time. See CrashFixes.cpp.
#include <Plugin.hpp>
#include <Logger.h>

namespace xpbugfix
{
    /// Installs every crash guard this build knows. Each one is located and verified on its own;
    /// one that does not match is logged and skipped, and the rest still install. Returns the
    /// number installed.
    int InstallCrashFixes(nwn2::PluginHost host, Logger& logger);
}
