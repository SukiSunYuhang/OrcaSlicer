#pragma once

#include "libslic3r_automation/CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

Automation::ToolResult call_tool_from_plugin(const std::string& tool_name, const nlohmann::json& args);

void allow_plugin_scope(const std::string& plugin_key);
void revoke_plugin_scope(const std::string& plugin_key);

// Test seams (always unset in production).
void set_plugin_tool_caller_for_testing(Automation::ToolCaller* caller);
void set_ui_thread_override_for_testing(std::optional<bool> is_ui_thread);

}}} // namespace Slic3r::GUI::Mcp
