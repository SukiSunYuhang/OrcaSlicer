#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/PluginOps.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json plugin_summary_to_json(const Ops::PluginSummary& p)
{
    json caps = json::array();
    for (const auto& c : p.capabilities) {
        caps.push_back(json{
            {"name", c.name},
            {"type", c.type},
            {"enabled", c.enabled},
        });
    }
    return json{
        {"plugin_key", p.plugin_key},
        {"name", p.name},
        {"version", p.version},
        {"installed_version", p.installed_version},
        {"description", p.description},
        {"author", p.author},
        {"enabled", p.enabled},
        {"loaded", p.loaded},
        {"is_cloud", p.is_cloud},
        {"error", p.error},
        {"capabilities", std::move(caps)},
    };
}

} // namespace

void register_plugin_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "plugin_list";
    list_cmd.title       = "List installed plugins";
    list_cmd.group       = "Plugins";
    list_cmd.description = "List discovered Snapmaker Orca plugins with their load status, capabilities, and error messages.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Inspect;
    list_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"include_invalid", {{"type", "boolean"}, {"description", "Include invalid plugin packages. Default false."}}},
         }},
    };
    list_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const bool include_invalid = args.value("include_invalid", false);
        const auto summaries       = Ops::list_plugins(include_invalid);

        json items = json::array();
        for (const auto& s : summaries)
            items.push_back(plugin_summary_to_json(s));

        return Automation::ToolResult::ok({{"count", items.size()}, {"plugins", std::move(items)}});
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand enable_cmd;
    enable_cmd.key         = "plugin_enable";
    enable_cmd.title       = "Enable or disable a plugin";
    enable_cmd.group       = "Plugins";
    enable_cmd.description = "Load (enable=true) or unload (enable=false) an installed plugin by plugin_key.";
    enable_cmd.listed      = true;
    enable_cmd.guard       = Automation::CommandGuard::Mutate;
    enable_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"plugin_key", "enabled"})},
        {"properties",
         {
             {"plugin_key", {{"type", "string"}, {"minLength", 1}, {"description", "Target plugin_key from plugin_list."}}},
             {"enabled", {{"type", "boolean"}, {"description", "True to load and enable the plugin; false to unload it."}}},
             {"wait_s", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 120}, {"description", "Wait timeout in seconds when loading. Default 15."}}},
         }},
    };
    enable_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string key     = args.at("plugin_key").get<std::string>();
        const bool        enabled = args.at("enabled").get<bool>();
        const auto        timeout = std::chrono::milliseconds(static_cast<long long>(args.value("wait_s", 15.0) * 1000.0));

        auto res = Ops::set_plugin_enabled(key, enabled, timeout);
        if (!res)
            return refusal_to_result(res.refusal());
        return Automation::ToolResult::ok(plugin_summary_to_json(res.value()));
    };
    catalog.add(std::move(enable_cmd));

    Automation::NativeCommand reload_cmd;
    reload_cmd.key         = "plugin_reload";
    reload_cmd.title       = "Reload a plugin";
    reload_cmd.group       = "Plugins";
    reload_cmd.description = "Unload and freshly reload a plugin by plugin_key so updated code or operations take effect.";
    reload_cmd.listed      = true;
    reload_cmd.guard       = Automation::CommandGuard::Mutate;
    reload_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"plugin_key"})},
        {"properties",
         {
             {"plugin_key", {{"type", "string"}, {"minLength", 1}, {"description", "Target plugin_key from plugin_list."}}},
             {"wait_s", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 120}, {"description", "Wait timeout in seconds. Default 15."}}},
         }},
    };
    reload_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string key     = args.at("plugin_key").get<std::string>();
        const auto        timeout = std::chrono::milliseconds(static_cast<long long>(args.value("wait_s", 15.0) * 1000.0));

        auto res = Ops::reload_plugin(key, timeout);
        if (!res)
            return refusal_to_result(res.refusal());
        return Automation::ToolResult::ok(plugin_summary_to_json(res.value()));
    };
    catalog.add(std::move(reload_cmd));

    Automation::NativeCommand uninstall_cmd;
    uninstall_cmd.key         = "plugin_uninstall";
    uninstall_cmd.title       = "Uninstall a plugin";
    uninstall_cmd.group       = "Plugins";
    uninstall_cmd.description = "Unload and delete a local plugin package by plugin_key.";
    uninstall_cmd.listed      = true;
    uninstall_cmd.destructive = true;
    uninstall_cmd.guard       = Automation::CommandGuard::Mutate;
    uninstall_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"plugin_key"})},
        {"properties",
         {
             {"plugin_key", {{"type", "string"}, {"minLength", 1}, {"description", "Target plugin_key to delete."}}},
         }},
    };
    uninstall_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string key = args.at("plugin_key").get<std::string>();
        auto              res = Ops::uninstall_plugin(key);
        if (!res)
            return refusal_to_result(res.refusal());
        return Automation::ToolResult::ok({{"plugin_key", key}, {"uninstalled", true}});
    };
    catalog.add(std::move(uninstall_cmd));

    Automation::NativeCommand refresh_cmd;
    refresh_cmd.key         = "plugin_refresh";
    refresh_cmd.title       = "Rescan plugins directory";
    refresh_cmd.group       = "Plugins";
    refresh_cmd.description = "Rescan plugin directories for newly added, removed, or modified plugin manifests.";
    refresh_cmd.listed      = true;
    refresh_cmd.guard       = Automation::CommandGuard::Mutate;
    refresh_cmd.run         = [](const json&, Automation::ToolContext&) -> Automation::ToolResult {
        return Automation::ToolResult::ok({{"count", Ops::refresh_plugins()}});
    };
    catalog.add(std::move(refresh_cmd));

    Automation::NativeCommand install_cmd;
    install_cmd.key         = "plugin_install_local";
    install_cmd.title       = "Install a local plugin package";
    install_cmd.group       = "Plugins";
    install_cmd.description = "Install a local Snapmaker Orca plugin from an absolute .py, .zip/.orca, or directory path.";
    install_cmd.listed      = true;
    install_cmd.guard       = Automation::CommandGuard::Mutate;
    install_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute path to the local plugin file or directory."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite if a plugin with the same key is already installed. Default false."}}},
         }},
    };
    install_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string path      = args.at("path").get<std::string>();
        const bool        overwrite = args.value("overwrite", false);
        auto              res       = Ops::install_local_plugin(path, overwrite);
        if (!res)
            return refusal_to_result(res.refusal());
        return Automation::ToolResult::ok(plugin_summary_to_json(res.value()));
    };
    catalog.add(std::move(install_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
