#pragma once
// Lists the server on the NWN2 master servers so NWNScry and the other lists show it, or keeps it
// off them.
//
// EE dropped the check-in 1.23 sent (xp_bugfix forwarded it to Skywing's master) but still
// answers the master's queries. Listed, this sends the check-in instead, every 5 minutes, with the
// port the game socket is bound to. Unlisted, it drops the master's queries before the game sees
// them, as NWNX4's xp_bugfix did, so the master never hears back and lets go of an address it
// already knew.
//
// A master that wants more than Skywing's protocol carries asks for a report after the check-in.
// The report marks the server as EE and carries the list fields from the config (the Discord
// invite and the world's name, so far). Skywing's master never asks, so it never gets one.
//
// With listed_address, the report also states where players reach the server. The master then
// asks at that address, on the game port, and is answered from the game socket.

#include <Config.h>
#include <Logger.h>

#include <filesystem>
#include <memory>

namespace nwn2mod
{
    class MasterServer
    {
    public:
        /// Hooks bind, plus recvfrom when unlisted or when listed_address is set, and starts the
        /// check-in thread when listed.
        /// `configPath` is read again before each check-in, so the list fields can be edited
        /// while the server runs.
        static bool Install(std::shared_ptr<Logger> logger, const Config& config,
                            std::filesystem::path configPath);
    };
}
