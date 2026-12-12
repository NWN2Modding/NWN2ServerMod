#pragma once
// MemoryConstants: upstream's InitialAttachmentPointCount and InitialAreaAABBCount - two
// allocation sizes the stock server sets far larger than our world needs. See
// MemoryConstants.cpp.
#include <Plugin.hpp>
#include <Logger.h>

#include <cstdint>

namespace xpbugfix
{
    /// How many attachment points a game object allocates on its first one. Stock 16; must be
    /// 1..15. Returns false, having changed nothing, if the code differs from what is expected.
    bool InstallInitialAttachmentPointCount(nwn2::PluginHost host, Logger& logger, uint32_t count);

    /// How many collision AABBs an area allocates when it is created. Stock 2000; must be
    /// 1..1999. Returns false, having changed nothing, if the code differs from what is expected.
    bool InstallInitialAreaAABBCount(nwn2::PluginHost host, Logger& logger, uint32_t count);
}
