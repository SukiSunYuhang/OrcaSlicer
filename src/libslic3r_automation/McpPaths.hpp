#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace Slic3r { namespace Automation {

struct DiscoveryInfo
{
    int           port = 0;
    std::uint64_t pid  = 0;
    std::string   url;
    std::string   token_file;
    std::string   version;
};

std::string mcp_dir(const std::string& data_dir);
std::string token_file_path(const std::string& data_dir);
std::string discovery_file_path(const std::string& data_dir);

bool write_discovery_file(const std::string& data_dir, int port, std::uint64_t pid, const std::string& url,
                          const std::string& token_file, const std::string& version, std::string& err);
void remove_discovery_file(const std::string& data_dir, std::uint64_t expected_pid = 0, bool force = false);
std::optional<DiscoveryInfo> read_discovery_file(const std::string& data_dir);

}} // namespace Slic3r::Automation
