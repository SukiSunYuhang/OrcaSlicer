#pragma once

#include "Outcome.hpp"

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

struct PluginCapabilitySummary
{
    std::string name;
    std::string type;
    bool        enabled = false;
};

struct PluginSummary
{
    std::string                          plugin_key;
    std::string                          name;
    std::string                          version;
    std::string                          installed_version;
    std::string                          description;
    std::string                          author;
    bool                                 enabled  = false;
    bool                                 loaded   = false;
    bool                                 is_cloud = false;
    std::string                          error;
    std::vector<PluginCapabilitySummary> capabilities;
};

std::vector<PluginSummary> list_plugins(bool include_invalid);
Outcome<PluginSummary>     set_plugin_enabled(const std::string& plugin_key, bool enabled, std::chrono::milliseconds wait_timeout);
Outcome<PluginSummary>     reload_plugin(const std::string& plugin_key, std::chrono::milliseconds wait_timeout);
Outcome<Done>              uninstall_plugin(const std::string& plugin_key);
std::size_t                refresh_plugins();

Outcome<Done>          validate_local_plugin_path(const std::string& path);
Outcome<PluginSummary> install_local_plugin(const std::string& path, bool overwrite);

}}} // namespace Slic3r::GUI::Ops
