#pragma once
#include "Yaml.h"
#include <expected>
#include <filesystem>
#include <vector>

/// <summary>The <c>nwn2mod.config</c> YAML schema; see the README for the full field reference.</summary>
struct Config
{
    /// <summary>The full path to <c>NWN2Server64.exe</c>.</summary>
    std::string server_exe;

    /// <summary>The arguments passed to <see cref="server_exe"/> when executed.</summary>
    std::string server_args;

    /// <summary>The working directory for <see cref="server_exe"/>. Defaults to its parent path.</summary>
    std::optional<std::string> server_directory;

    /// <summary>The full path to <c>NWN2ModLoader.dll</c>. Defaults to the same parent path as the launcher executable.</summary>
    std::optional<std::string> loader_dll;

    /// <summary>The full path to a log file written to by <c>NWN2ModLoader.dll</c>. No log file is created if omitted.</summary>
    std::optional<std::string> loader_log;

    /// <summary>The full path to a log file written to by the launcher. No log file is created if omitted.</summary>
    std::optional<std::string> server_log;

    /// <summary>If <see langword="true"/>, logs are additionally emitted via <c>OutputDebugString</c>. Defaults to <see langword="false"/>.</summary>
    std::optional<bool> debug_log;

    /// <summary>If <see langword="true"/>, logs are additionally emitted to stdout/stderr. Defaults to <see langword="true"/>.</summary>
    std::optional<bool> std_log;

    /// <summary>Full paths to plugin DLLs to load, in order. No plugins are loaded if omitted.</summary>
    std::optional<std::vector<std::string>> plugins;

    /// <summary>If <see langword="true"/>, the module is hard-linked into the server's working copy rather than copied into it. Defaults to <see langword="true"/>.</summary>
    std::optional<bool> fast_module_load;

    /// <summary>If <see langword="true"/>, the loader logs each connecting player's platform identity - the platform user id that replaces the pre-EE CD key - and scripts can read it. Defaults to <see langword="true"/>.</summary>
    std::optional<bool> log_player_identities;

    /// <summary>If <see langword="true"/>, the server checks in with the NWN2 master server so NWNScry and the other server lists show it, like xp_bugfix did. If <see langword="false"/>, it also ignores the master server's queries, so the lists drop it. Defaults to <see langword="true"/>.</summary>
    std::optional<bool> master_server;

    /// <summary>The master servers to check in with, each <c>host</c> or <c>host:port</c> (6121 if left out). One name or a list. Defaults to <c>list.sundren.duckdns.org</c>, <c>servers.nwn2legends.com</c> and Skywing's, <c>nwn2.mst.valhallalegends.com</c>.</summary>
    std::optional<std::vector<std::string>> master_servers;

    /// <summary>The server's Discord invite, as a link or the bare code, for server lists that show one. Read again at every check-in, so it can be edited while the server runs.</summary>
    std::optional<std::string> discord;

    /// <summary>The world this server is part of, for a world that runs several servers. Server lists show servers with the same name together. Read again at every check-in. Leave it out for a world of one server.</summary>
    std::optional<std::string> world_name;

    /// <summary>Where players reach the server, as <c>IPv4:port</c>, for a server whose own traffic leaves from another address (a load balancer with separate outbound NAT). The lists show the server there and ask at that address to confirm it. Read at start-up. Leave it out otherwise.</summary>
    std::optional<std::string> listed_address;

    /// <summary>Service only: restart the server whenever it exits. Defaults to <see langword="true"/>.</summary>
    std::optional<bool> restart_on_exit;

    /// <summary>Service only: seconds before restarting the server. Defaults to 5.</summary>
    std::optional<int> restart_delay;

    /// <summary>Service only: seconds a stop waits for a clean shutdown before ending the server. Defaults to 180.</summary>
    std::optional<int> stop_timeout;

    /// <summary>TEMP and TMP for the server, where it puts CURRENTGAME and LOGS.</summary>
    std::optional<std::string> temp_dir;

    /// <summary>CPU cores the server runs on, numbered from 0. One number or a list.</summary>
    std::optional<std::vector<int>> cpu;

    /// <summary>Parses a config from a YAML string.</summary>
    /// <param name="src">The YAML text.</param>
    /// <returns>The parsed config, or an error message on failure.</returns>
    static std::expected<Config, std::string> FromString(std::string_view src);

    /// <summary>Parses a config from a YAML file.</summary>
    /// <param name="path">The full path to the config file.</param>
    /// <returns>The parsed config, or an error message on failure.</returns>
    static std::expected<Config, std::string> FromFile(std::filesystem::path path);
};

/// <summary>Lets <c>YAML::Node</c> (de)serialize <see cref="Config"/> - see <c>Yaml.h</c> for the general-purpose parsing entry points.</summary>
template <>
struct YAML::convert<Config>
{
    /// <summary>Encodes a <see cref="Config"/> to YAML.</summary>
    static Node encode(const Config& c)
    {
        Node node;
        node["server_exe"] = c.server_exe;
        node["server_args"] = c.server_args;
        node["server_directory"] = c.server_directory;
        node["loader_dll"] = c.loader_dll;
        node["loader_log"] = c.loader_log;
        node["server_log"] = c.server_log;
        node["debug_log"] = c.debug_log;
        node["std_log"] = c.std_log;
        node["plugins"] = c.plugins;
        node["fast_module_load"] = c.fast_module_load;
        node["log_player_identities"] = c.log_player_identities;
        node["master_server"] = c.master_server;
        node["master_servers"] = c.master_servers;
        node["discord"] = c.discord;
        node["world_name"] = c.world_name;
        node["listed_address"] = c.listed_address;
        node["restart_on_exit"] = c.restart_on_exit;
        node["restart_delay"] = c.restart_delay;
        node["stop_timeout"] = c.stop_timeout;
        node["temp_dir"] = c.temp_dir;
        node["cpu"] = c.cpu;
        return node;
    }

    /// <summary>Decodes a <see cref="Config"/> from YAML.</summary>
    static bool decode(const Node& node, Config& c)
    {
        if (!node.IsMap())
        {
            return false;
        }

        c.server_exe = node["server_exe"].as<std::string>();
        c.server_args = node["server_args"].as<std::string>();

        // The plain (no-fallback) Node::as<T>() throws immediately for a key that's absent
        // entirely (an "invalid" node, distinct from IsNull()) without ever calling our
        // convert<optional<T>>::decode below - so a fallback must be passed here to cover that
        // case. decode() itself still handles the "present but explicitly null" case.
        c.server_directory = node["server_directory"].as<std::optional<std::string>>(std::nullopt);
        c.loader_dll = node["loader_dll"].as<std::optional<std::string>>(std::nullopt);
        c.loader_log = node["loader_log"].as<std::optional<std::string>>(std::nullopt);
        c.server_log = node["server_log"].as<std::optional<std::string>>(std::nullopt);
        c.debug_log = node["debug_log"].as<std::optional<bool>>(std::nullopt);
        c.std_log = node["std_log"].as<std::optional<bool>>(std::nullopt);
        c.plugins = node["plugins"].as<std::optional<std::vector<std::string>>>(std::nullopt);
        c.fast_module_load = node["fast_module_load"].as<std::optional<bool>>(std::nullopt);
        c.log_player_identities = node["log_player_identities"].as<std::optional<bool>>(std::nullopt);
        c.master_server = node["master_server"].as<std::optional<bool>>(std::nullopt);
        if (node["master_servers"] && node["master_servers"].IsScalar())
        {
            c.master_servers = std::vector<std::string>{ node["master_servers"].as<std::string>() };
        }
        else
        {
            c.master_servers = node["master_servers"].as<std::optional<std::vector<std::string>>>(std::nullopt);
        }
        c.discord = node["discord"].as<std::optional<std::string>>(std::nullopt);
        c.world_name = node["world_name"].as<std::optional<std::string>>(std::nullopt);
        c.listed_address = node["listed_address"].as<std::optional<std::string>>(std::nullopt);
        c.restart_on_exit = node["restart_on_exit"].as<std::optional<bool>>(std::nullopt);
        c.restart_delay = node["restart_delay"].as<std::optional<int>>(std::nullopt);
        c.stop_timeout = node["stop_timeout"].as<std::optional<int>>(std::nullopt);
        c.temp_dir = node["temp_dir"].as<std::optional<std::string>>(std::nullopt);
        if (node["cpu"] && node["cpu"].IsScalar())
        {
            c.cpu = std::vector<int>{ node["cpu"].as<int>() };
        }
        else
        {
            c.cpu = node["cpu"].as<std::optional<std::vector<int>>>(std::nullopt);
        }
        return true;
    }
};

