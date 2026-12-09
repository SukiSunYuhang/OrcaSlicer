#include "McpPluginCaller.hpp"

#include "AutomationRuntime.hpp"
#include "NativeCommands.hpp"
#include "libslic3r_automation/McpArguments.hpp"
#include "libslic3r_automation/McpCore.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"

#include <boost/log/trivial.hpp>
#include <wx/app.h>
#include <wx/thread.h>

#include <mutex>
#include <unordered_set>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

constexpr int kMaxPluginToolDepth = 4;

std::mutex                      g_scope_mutex;
std::unordered_set<std::string> g_revoked_plugins;
Automation::ToolCaller*         g_test_caller = nullptr;
std::optional<bool>             g_ui_thread_override;
thread_local int                g_call_depth = 0;

struct DepthGuard
{
    explicit DepthGuard(int& d) : depth(d) { ++depth; }
    ~DepthGuard() { --depth; }
    int& depth;
};

bool is_plugin_revoked(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_scope_mutex);
    return g_revoked_plugins.find(plugin_key) != g_revoked_plugins.end();
}

} // namespace

void allow_plugin_scope(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_scope_mutex);
    g_revoked_plugins.erase(plugin_key);
}

void revoke_plugin_scope(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_scope_mutex);
    g_revoked_plugins.insert(plugin_key);
}

void set_plugin_tool_caller_for_testing(Automation::ToolCaller* caller)
{
    std::lock_guard<std::mutex> lock(g_scope_mutex);
    g_test_caller = caller;
}

void set_ui_thread_override_for_testing(std::optional<bool> is_ui_thread)
{
    std::lock_guard<std::mutex> lock(g_scope_mutex);
    g_ui_thread_override = is_ui_thread;
}

Automation::ToolResult call_tool_from_plugin(const std::string& tool_name, const nlohmann::json& args)
{
    std::optional<bool>     ui_override;
    Automation::ToolCaller* test_caller = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_scope_mutex);
        ui_override = g_ui_thread_override;
        test_caller = g_test_caller;
    }

    const bool on_ui_thread = ui_override.has_value() ? *ui_override : (wxTheApp != nullptr && wxIsMainThread());
    if (on_ui_thread) {
        return Automation::ToolResult::error(
            "orca.host.tools.call() cannot be called synchronously from the UI thread",
            {{"code", "ui_thread_forbidden"}});
    }

    if (g_call_depth >= kMaxPluginToolDepth) {
        return Automation::ToolResult::error(
            "Nested orca.host.tools.call() recursion depth exceeded",
            {{"code", "recursion_limit"}});
    }
    DepthGuard depth_guard(g_call_depth);

    const std::string plugin_key = PluginAuditManager::instance().current_plugin();
    if (plugin_key.empty()) {
        return Automation::ToolResult::error(
            "orca.host.tools.call() must be called inside a plugin execution context",
            {{"code", "no_plugin_context"}});
    }

    if (is_plugin_revoked(plugin_key)) {
        return Automation::ToolResult::error(
            "Plugin has been unloaded or revoked: " + plugin_key,
            {{"code", "plugin_unloaded"}});
    }

    if (!PluginAuditManager::instance().check_tools_permission(plugin_key, /*prompt_if_missing=*/true)) {
        return Automation::ToolResult::error(
            "Plugin \"" + plugin_key + "\" is not permitted to invoke orca.host.tools",
            {{"code", "tools_not_allowed"}});
    }

    const auto& catalog = NativeCommands::instance();
    const auto  cmd     = catalog.lookup(tool_name);
    if (!cmd) {
        return Automation::ToolResult::error(
            catalog.unknown_command(tool_name, true),
            {{"code", "unknown_tool"}, {"did_you_mean", catalog.similar(tool_name)}});
    }

    nlohmann::json validated = args.is_null() ? nlohmann::json::object() : args;
    if (!validated.is_object()) {
        return Automation::ToolResult::error("Tool arguments must be a JSON object", {{"code", "invalid_arguments"}});
    }
    Automation::normalize_arguments(*cmd, validated);
    if (const std::string err = Automation::validate_arguments(*cmd, validated); !err.empty()) {
        return Automation::ToolResult::error(err, {{"code", "invalid_arguments"}});
    }

    Automation::ToolCaller* caller = test_caller;
    if (caller == nullptr) {
        if (wxTheApp == nullptr || wxGetApp().is_closing()) {
            return Automation::ToolResult::error(
                "Application runtime is not available",
                {{"code", "runtime_unavailable"}});
        }
        AutomationRuntime* rt = wxGetApp().ensure_automation_runtime();
        if (rt == nullptr) {
            return Automation::ToolResult::error(
                "Automation runtime is shutting down",
                {{"code", "runtime_unavailable"}});
        }
        caller = &rt->core();
    }

    Automation::CallOrigin origin;
    origin.source = "plugin";
    origin.client = plugin_key;

    const Automation::ToolResult res = caller->call(tool_name, validated, origin);
    BOOST_LOG_TRIVIAL(info) << "[MCP plugin] plugin=" << plugin_key << " tool=" << tool_name
                            << " ok=" << (!res.is_error ? "true" : "false");
    return res;
}

}}} // namespace Slic3r::GUI::Mcp
