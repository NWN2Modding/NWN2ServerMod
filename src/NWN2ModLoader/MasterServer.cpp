#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include "MasterServer.h"
#include "PEPattern.h"

#include <detours.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    // The two that take reports, then Skywing's, which NWNScry reads. Skywing's never asks for a
    // report, so it goes last: the wait for one holds up nobody.
    constexpr const char* kDefaultMasters[] = {
        "list.sundren.duckdns.org",
        "servers.nwn2legends.com",
        "nwn2.mst.valhallalegends.com",
    };
    constexpr uint16_t kMasterPort = 6121;
    constexpr DWORD kReplyWaitMs = 2000;
    constexpr int kMaxReplies = 4;

    // The game socket's bind, in the UDP transport (+0xD0AA80 in 1.0.23.2136):
    //   movzx ecx, word [rbx+8]; call [htons]; mov [rbp-57h], ax; mov r8d, 10h;
    //   lea rdx, [rbp-59h]; mov rcx, [rbx]; call [bind]; cmp eax, -1
    // With -port, EE binds here twice: first at its default 5121, then, once it reads the command
    // line, it tears that transport down and binds a new one at the -port value. So the last bind
    // from here is the port players reach, and the first one is not.
    constexpr const char* kGameBindPattern =
        "0F B7 4B 08 FF 15 ?? ?? ?? ?? 66 89 45 A9 41 B8 10 00 00 00 48 8D 55 A7 48 8B 0B "
        "FF 15 ?? ?? ?? ?? 83 F8 FF";
    constexpr size_t kBindCallOffset = 27;   // the FF 15 that calls bind
    constexpr size_t kBindReturnOffset = 33; // the instruction after it

    using BindFunc = int(WSAAPI*)(SOCKET, const sockaddr*, int);
    using RecvFromFunc = int(WSAAPI*)(SOCKET, char*, int, int, sockaddr*, int*);
    BindFunc g_realBind = nullptr;
    RecvFromFunc g_realRecvFrom = nullptr;

    std::shared_ptr<Logger> g_logger;

    // Where the game socket is bound from. Without the pattern (another EE build), any UDP bind
    // from inside the exe counts instead, and the last one wins.
    const uint8_t* g_bindReturn = nullptr;
    uintptr_t g_imageStart = 0;
    uintptr_t g_imageEnd = 0;

    std::atomic<SOCKET> g_gameSocket = INVALID_SOCKET;
    std::atomic<uint16_t> g_gamePort = 0;
    HANDLE g_portFound = nullptr;
    std::atomic<bool> g_loggedIgnore = false;
    std::atomic<bool> g_loggedAnswer = false;
    bool g_listed = true;

    // Variables, not constants, so the tests can shorten them.
    DWORD g_firstDelayMs = 60 * 1000; // let the module load first
    DWORD g_intervalMs = 5 * 60 * 1000;

    struct Master
    {
        std::string host;
        std::string port;
        bool reached = true;
        bool asked = false;      // has asked for a report since the fields last changed
    };

    // Set by Install, before any hook or thread uses them.
    std::vector<Master> g_masters;
    std::vector<uint16_t> g_masterPorts;
    std::filesystem::path g_configPath;

    /// A field of the report: a name the master knows, and its value.
    using Fields = std::vector<std::pair<std::string, std::string>>;
    Fields g_fields;    // what a master is told; the game thread reads it too, under the lock
    std::mutex g_fieldsLock;

    std::vector<char> BuildReport(const char* token, uint16_t port, const Fields& fields);

    bool IsGameBind(const void* returnAddress)
    {
        if (g_bindReturn)
        {
            return returnAddress == g_bindReturn;
        }

        auto at = reinterpret_cast<uintptr_t>(returnAddress);
        return at >= g_imageStart && at < g_imageEnd;
    }

    int WSAAPI BindHook(SOCKET s, const sockaddr* name, int nameLength)
    {
        const void* caller = _ReturnAddress();
        int result = g_realBind(s, name, nameLength);

        // sin_port lines up for IPv4 and IPv6.
        if (result == 0 && IsGameBind(caller) && name
            && nameLength >= static_cast<int>(sizeof(sockaddr_in))
            && (name->sa_family == AF_INET || name->sa_family == AF_INET6))
        {
            uint16_t port = ::ntohs(reinterpret_cast<const sockaddr_in*>(name)->sin_port);
            int type = 0;
            int size = sizeof(type);
            if (port != 0
                && ::getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &size) == 0
                && type == SOCK_DGRAM)
            {
                g_gameSocket = s;
                g_gamePort = port;
                ::SetEvent(g_portFound);
                (*g_logger)("master_server: game socket bound to port {}.", port);
            }
        }
        return result;
    }

    /// A master's queries carry its own port, 6121 unless configured, where a player's game puts
    /// its own. BNXI (server info) and BNDS (description) are 6 bytes; BNES (name) adds a cookie
    /// byte.
    bool IsMasterQuery(const char* data, int length)
    {
        if (length != 6 && length != 7)
        {
            return false;
        }

        uint16_t port = 0;
        std::memcpy(&port, data + 4, sizeof(port));
        if (std::find(g_masterPorts.begin(), g_masterPorts.end(), port) == g_masterPorts.end())
        {
            return false;
        }

        return (length == 6 && (std::memcmp(data, "BNXI", 4) == 0 || std::memcmp(data, "BNDS", 4) == 0))
            || (length == 7 && std::memcmp(data, "BNES", 4) == 0);
    }

    /// BMRQ at the game port: a master confirming listed_address. The report goes back from the
    /// game socket, so it leaves from the address players use, as the game's own replies do.
    void AnswerReportRequest(SOCKET s, const char* request, const sockaddr* to, int toLength)
    {
        Fields fields;
        {
            std::lock_guard lock(g_fieldsLock);
            fields = g_fields;
        }

        std::vector<char> report = BuildReport(request + 4, g_gamePort, fields);
        ::sendto(s, report.data(), static_cast<int>(report.size()), 0, to, toLength);

        if (!g_loggedAnswer.exchange(true))
        {
            (*g_logger)("master_server: a list asked at the game port and was answered; it lists the server at listed_address.");
        }
    }

    /// Unlisted, drops the master's queries. Listed with listed_address, answers its report
    /// request. Either packet is read past, so the game gets the next datagram, or the 1 ms
    /// receive timeout its socket already uses, as if the packet had never come.
    int WSAAPI RecvFromHook(SOCKET s, char* buffer, int length, int flags, sockaddr* from, int* fromLength)
    {
        const int fromCapacity = fromLength ? *fromLength : 0;
        for (;;)
        {
            int received = g_realRecvFrom(s, buffer, length, flags, from, fromLength);
            if (received <= 0 || s != g_gameSocket || (flags & MSG_PEEK) != 0)
            {
                return received;
            }

            if (g_listed)
            {
                if (received != 12 || std::memcmp(buffer, "BMRQ", 4) != 0 || !from || !fromLength)
                {
                    return received;
                }
                AnswerReportRequest(s, buffer, from, *fromLength);
            }
            else if (!IsMasterQuery(buffer, received))
            {
                return received;
            }
            else if (!g_loggedIgnore.exchange(true))
            {
                (*g_logger)("master_server: ignored a query from the master server; it will list the server as offline.");
            }

            if (fromLength)
            {
                *fromLength = fromCapacity;
            }
        }
    }

    std::string Trim(std::string_view text)
    {
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) { text.remove_prefix(1); }
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) { text.remove_suffix(1); }
        return std::string(text);
    }

    /// The fields the lists can show, from the config. To report another, add its key to Config
    /// and one line here: the name is what the master looks for.
    Fields ListFields(const Config& config)
    {
        Fields fields;
        auto add = [&](const char* name, const std::optional<std::string>& value)
        {
            if (value && !Trim(*value).empty())
            {
                fields.emplace_back(name, Trim(*value));
            }
        };

        add("discord", config.discord);
        add("world", config.world_name);
        add("address", config.listed_address);
        return fields;
    }

    /// True if the master will find an invite in `value`: a bare code, or a discord.gg/ or
    /// discord.com/invite/ link, with or without https://. Only for a warning; the value is sent
    /// as written and the master decides.
    bool LooksLikeInvite(std::string_view value)
    {
        for (std::string_view prefix : { "https://", "http://", "www.", "discord.gg/", "discord.com/invite/",
                                         "discordapp.com/invite/" })
        {
            if (value.starts_with(prefix))
            {
                value.remove_prefix(prefix.size());
            }
        }

        return value.size() >= 2 && value.size() <= 32
            && std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isalnum(c) || c == '-'; });
    }

    /// True for an IPv4 address and port, the only form a master takes for listed_address.
    bool LooksLikeAddress(const std::string& value)
    {
        const auto colon = value.rfind(':');
        in_addr address{};
        if (colon == std::string::npos || ::inet_pton(AF_INET, value.substr(0, colon).c_str(), &address) != 1)
        {
            return false;
        }

        const std::string port = value.substr(colon + 1);
        return !port.empty() && port.size() <= 5
            && std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); })
            && std::stoi(port) >= 1 && std::stoi(port) <= 65535;
    }

    std::string Describe(const Fields& fields)
    {
        std::string text;
        for (const auto& [name, value] : fields)
        {
            text += std::format("{}{} {}", text.empty() ? "" : ", ", name, value);
        }
        return text.empty() ? "no list fields" : text;
    }

    void WarnAboutFields(const Fields& fields)
    {
        for (const auto& [name, value] : fields)
        {
            if (value.size() > 255)
            {
                (*g_logger)(Logger::Level::Warning, "master_server: {} is over 255 characters and won't be reported.",
                            name);
            }
            else if (name == "discord" && !LooksLikeInvite(value))
            {
                (*g_logger)(Logger::Level::Warning, "master_server: discord '{}' isn't an invite code or a "
                            "discord.gg link; the lists will likely leave it out.", value);
            }
            else if (name == "world" && value.size() > 64)
            {
                (*g_logger)(Logger::Level::Warning, "master_server: world_name is over 64 characters; the lists "
                            "will cut it there.");
            }
            else if (name == "address" && !LooksLikeAddress(value))
            {
                (*g_logger)(Logger::Level::Warning, "master_server: listed_address '{}' isn't an IPv4 address and "
                            "port, like 203.0.113.7:5121; the lists will ignore it.", value);
            }
        }
    }

    /// BMRP: the master's token back, the game port, then each field as two length-prefixed strings.
    std::vector<char> BuildReport(const char* token, uint16_t port, const Fields& fields)
    {
        std::vector<char> packet = { 'B', 'M', 'R', 'P' };
        packet.insert(packet.end(), token, token + 8);
        packet.push_back(static_cast<char>(port & 0xFF));
        packet.push_back(static_cast<char>(port >> 8));

        for (const auto& [name, value] : fields)
        {
            if (name.empty() || name.size() > 255 || value.empty() || value.size() > 255)
            {
                continue;
            }
            packet.push_back(static_cast<char>(name.size()));
            packet.insert(packet.end(), name.begin(), name.end());
            packet.push_back(static_cast<char>(value.size()));
            packet.insert(packet.end(), value.begin(), value.end());
        }
        return packet;
    }

    struct CheckInResult
    {
        bool sent = false;
        bool reported = false;
    };

    /// BMST, then the report if the master asks for one. The master ties its token to the address
    /// the check-in came from, so the report leaves from the same socket; the game port is in both
    /// packets, so that socket need not be the game's.
    CheckInResult CheckIn(const Master& master, uint16_t port, const Fields& fields)
    {
        CheckInResult result;

        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* address = nullptr;
        if (::getaddrinfo(master.host.c_str(), master.port.c_str(), &hints, &address) != 0 || !address)
        {
            return result;
        }

        SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET
            && ::connect(s, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0)
        {
            DWORD wait = kReplyWaitMs;
            ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));

            const char checkIn[6] = { 'B', 'M', 'S', 'T', static_cast<char>(port & 0xFF), static_cast<char>(port >> 8) };
            result.sent = ::send(s, checkIn, sizeof(checkIn), 0) == sizeof(checkIn);

            // BMSR acknowledges the check-in; BMRQ, from a master that takes reports, follows it.
            char reply[64];
            for (int i = 0; result.sent && i < kMaxReplies; ++i)
            {
                int length = ::recv(s, reply, sizeof(reply), 0);
                if (length <= 0)
                {
                    break;
                }
                if (length == 12 && std::memcmp(reply, "BMRQ", 4) == 0)
                {
                    std::vector<char> report = BuildReport(reply + 4, port, fields);
                    result.reported = ::send(s, report.data(), static_cast<int>(report.size()), 0)
                        == static_cast<int>(report.size());
                    break;
                }
            }
        }

        if (s != INVALID_SOCKET)
        {
            ::closesocket(s);
        }
        ::freeaddrinfo(address);
        return result;
    }

    DWORD WINAPI CheckInThread(void*)
    {
        WSADATA wsa;
        ::WSAStartup(MAKEWORD(2, 2), &wsa);

        ::WaitForSingleObject(g_portFound, INFINITE);
        ::Sleep(g_firstDelayMs);

        // Log changes only. The port is read every time, in case EE has bound it again, and so is
        // the config, so an edited field goes out with the next report.
        Fields fields = g_fields;
        bool configReadable = true;
        uint16_t announced = 0;
        for (;;)
        {
            auto config = Config::FromFile(g_configPath);
            if (config)
            {
                Fields current = ListFields(*config);
                if (current != fields)
                {
                    (*g_logger)("master_server: the config changed; now reporting {}.", Describe(current));
                    WarnAboutFields(current);
                    {
                        std::lock_guard lock(g_fieldsLock);
                        g_fields = current;
                    }
                    fields = std::move(current);
                    for (Master& master : g_masters) { master.asked = false; }
                }
            }
            else if (configReadable)
            {
                (*g_logger)(Logger::Level::Warning, "master_server: couldn't read the config ({}); "
                            "reporting what it held before.", config.error());
            }
            configReadable = config.has_value();

            uint16_t port = g_gamePort;
            for (Master& master : g_masters)
            {
                if (port != announced)
                {
                    (*g_logger)("master_server: game port {}; checking in with {} every 5 minutes.", port, master.host);
                }

                CheckInResult result = CheckIn(master, port, fields);
                if (result.sent != master.reached)
                {
                    if (result.sent)
                    {
                        (*g_logger)("master_server: reaching {} again.", master.host);
                    }
                    else
                    {
                        (*g_logger)(Logger::Level::Warning, "master_server: couldn't reach {}; will keep trying.",
                                    master.host);
                    }
                    master.reached = result.sent;
                }

                if (result.reported && !master.asked)
                {
                    (*g_logger)("master_server: {} takes reports; listed there as an EE server with {}.",
                                master.host, Describe(fields));
                    master.asked = true;
                }
            }
            announced = port;

            ::Sleep(g_intervalMs);
        }
    }

    /// "host" or "host:port" from master_servers. IPv4 names and addresses only.
    bool ParseMaster(std::string_view entry, Master& master, uint16_t& port)
    {
        std::string text = Trim(entry);
        port = kMasterPort;

        if (auto colon = text.rfind(':'); colon != std::string::npos)
        {
            std::string_view digits = std::string_view(text).substr(colon + 1);
            if (digits.empty() || digits.size() > 5
                || !std::all_of(digits.begin(), digits.end(), [](unsigned char c) { return std::isdigit(c); }))
            {
                return false;
            }
            int value = std::stoi(std::string(digits));
            if (value < 1 || value > 65535)
            {
                return false;
            }
            port = static_cast<uint16_t>(value);
            text.resize(colon);
        }

        if (text.empty())
        {
            return false;
        }
        master.host = text;
        master.port = std::to_string(port);
        return true;
    }

    void ReadMasters(const Config& config)
    {
        g_masters.clear();
        g_masterPorts = { kMasterPort };

        for (const std::string& entry : config.master_servers.value_or(
                 std::vector<std::string>(std::begin(kDefaultMasters), std::end(kDefaultMasters))))
        {
            Master master;
            uint16_t port = 0;
            if (!ParseMaster(entry, master, port))
            {
                (*g_logger)(Logger::Level::Warning, "master_server: '{}' in master_servers isn't a host or "
                            "host:port; skipped.", entry);
                continue;
            }
            g_masters.push_back(std::move(master));
            if (std::find(g_masterPorts.begin(), g_masterPorts.end(), port) == g_masterPorts.end())
            {
                g_masterPorts.push_back(port);
            }
        }
    }

    /// Finds the game socket's bind call and checks that it really calls bind. Runs before
    /// Detours attaches, so the import slot still holds the real bind.
    void FindGameBind()
    {
        HMODULE exe = ::GetModuleHandleW(L"NWN2Server64.exe");
        MODULEINFO info{};
        if (exe && ::GetModuleInformation(::GetCurrentProcess(), exe, &info, sizeof(info)))
        {
            g_imageStart = reinterpret_cast<uintptr_t>(info.lpBaseOfDll);
            g_imageEnd = g_imageStart + info.SizeOfImage;
        }

        auto found = PEPattern::FindPatternUnique(L"NWN2Server64.exe", kGameBindPattern);
        if (!found)
        {
            (*g_logger)(Logger::Level::Warning, "master_server: couldn't find the game socket's bind ({}); "
                        "using the last UDP port the server binds.", found.error());
            return;
        }

        auto* match = static_cast<const uint8_t*>(*found);
        int32_t displacement = 0;
        std::memcpy(&displacement, match + kBindCallOffset + 2, sizeof(displacement));
        auto* slot = reinterpret_cast<void* const*>(match + kBindReturnOffset + displacement);
        if (*slot != reinterpret_cast<void*>(g_realBind))
        {
            (*g_logger)(Logger::Level::Warning, "master_server: the game socket's bind call doesn't go to bind; "
                        "using the last UDP port the server binds.");
            return;
        }

        g_bindReturn = match + kBindReturnOffset;
    }

    bool Hook(bool receive)
    {
        HMODULE ws2 = ::LoadLibraryW(L"ws2_32.dll");
        g_realBind = ws2 ? reinterpret_cast<BindFunc>(::GetProcAddress(ws2, "bind")) : nullptr;
        g_realRecvFrom = ws2 ? reinterpret_cast<RecvFromFunc>(::GetProcAddress(ws2, "recvfrom")) : nullptr;
        if (!g_realBind || !g_realRecvFrom)
        {
            (*g_logger)("master_server: couldn't find bind and recvfrom in ws2_32.dll.");
            return false;
        }

        FindGameBind();
        g_portFound = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);

        ::DetourTransactionBegin();
        ::DetourUpdateThread(::GetCurrentThread());
        ::DetourAttach(&(PVOID&)g_realBind, reinterpret_cast<PVOID>(&BindHook));
        if (receive)
        {
            ::DetourAttach(&(PVOID&)g_realRecvFrom, reinterpret_cast<PVOID>(&RecvFromHook));
        }
        LONG attached = ::DetourTransactionCommit();
        if (attached != NO_ERROR)
        {
            (*g_logger)("master_server: Detours refused to attach (error {}).", attached);
            return false;
        }
        return true;
    }
}

namespace nwn2mod
{
    bool MasterServer::Install(std::shared_ptr<Logger> logger, const Config& config,
                               std::filesystem::path configPath)
    {
        g_logger = std::move(logger);
        g_configPath = std::move(configPath);
        const bool listed = config.master_server.value_or(true);
        g_listed = listed;
        g_fields = ListFields(config);

        ReadMasters(config);

        // The game's receive path is only touched when there is something to catch on it.
        const bool answers = listed && config.listed_address && !Trim(*config.listed_address).empty();
        if (!Hook(!listed || answers))
        {
            if (listed)
            {
                (*g_logger)("master_server: the server won't be listed.");
            }
            else
            {
                (*g_logger)(Logger::Level::Warning, "master_server: the server will still answer the master server, "
                            "so an address it already knew stays listed.");
            }
            return false;
        }

        if (!listed)
        {
            (*g_logger)("master_server: off; not checking in, and ignoring the master server's queries.");
            return true;
        }

        if (g_masters.empty())
        {
            (*g_logger)(Logger::Level::Warning, "master_server: master_servers names no usable host; "
                        "the server won't be listed.");
            return false;
        }

        // What a master that asks will be told. Read again before every check-in.
        (*g_logger)("master_server: a list that asks is told this is an EE server with {}.", Describe(g_fields));
        WarnAboutFields(g_fields);

        HANDLE thread = ::CreateThread(nullptr, 0, CheckInThread, nullptr, 0, nullptr);
        if (thread)
        {
            ::CloseHandle(thread);
        }
        return true;
    }
}
