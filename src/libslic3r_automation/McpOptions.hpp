#pragma once

#include <exception>
#include <string>
#include <vector>

namespace Slic3r { namespace Automation {

inline constexpr int         kDefaultPort   = 13639;
inline constexpr const char* kModernVersion = "2026-07-28";
inline constexpr const char* kServerName    = "snapmaker-orca";
inline constexpr const char* kServerTitle   = "Snapmaker Orca";

inline const std::vector<std::string>& legacy_versions()
{
    static const std::vector<std::string> versions{"2025-11-25", "2025-06-18"};
    return versions;
}

inline int endpoint_port(int option_port, const std::string& setting)
{
    int port = option_port;
    if (port <= 0 && !setting.empty()) {
        try {
            std::size_t idx = 0;
            const int parsed = std::stoi(setting, &idx);
            if (idx == setting.size())
                port = parsed;
        } catch (const std::exception&) {
            port = 0;
        }
    }
    return (port >= 1 && port <= 65535) ? port : kDefaultPort;
}

}} // namespace Slic3r::Automation
