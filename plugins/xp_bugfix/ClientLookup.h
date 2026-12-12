#pragma once
// ClientLookup: upstream's GetClientObjectByObjectId and HasFeat shortcuts. See ClientLookup.cpp.
#include <Plugin.hpp>
#include <Logger.h>

namespace xpbugfix
{
    /// Replaces CServerExoAppInternal::GetClientObjectByObjectId and removes HasFeat's call to it.
    /// Each half is verified and installed on its own. Returns the number installed (0..2).
    int InstallClientLookup(nwn2::PluginHost host, Logger& logger);
}
