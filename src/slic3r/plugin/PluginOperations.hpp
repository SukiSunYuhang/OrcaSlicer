#pragma once

#include "libslic3r_automation/CommandCatalog.hpp"

#include <nlohmann/json.hpp>
#include <pybind11/pytypes.h>

#include <memory>
#include <string>

namespace Slic3r {

struct PluginOperationSpec
{
    std::string      name;
    std::string      title;
    std::string      description;
    nlohmann::json   input_schema = nlohmann::json::object();
    bool             read_only    = false;
    bool             destructive  = false;
    bool             idempotent   = false;
    pybind11::object handler;
};

class PluginOperations
{
public:
    static PluginOperations& instance();

    static bool is_valid_operation_name(const std::string& name);

    void stage(const std::string& capture_key, PluginOperationSpec spec);
    void discard_staged(const std::string& capture_key);
    void commit_staged(const std::string& capture_key, const std::string& plugin_key);
    void activate_plugin(const std::string& plugin_key);
    void remove_plugin(const std::string& plugin_key);
    void clear_all();

    bool is_plugin_active(const std::string& plugin_key) const;

    static std::unique_ptr<Automation::CommandSource> make_command_source();

private:
    PluginOperations();
    PluginOperations(const PluginOperations&)            = delete;
    PluginOperations& operator=(const PluginOperations&) = delete;
};

} // namespace Slic3r
