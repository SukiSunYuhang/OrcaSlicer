#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/McpArguments.hpp"
#include "libslic3r_automation/McpCore.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/NativeCommands.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

void register_catalog_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "tool_list";
    list_cmd.title       = "List all tools";
    list_cmd.group       = "Catalog";
    list_cmd.description = "List every command registered in Snapmaker Orca (both listed tools and unlisted/dynamic plugin tools). "
                           "Optional `group` filters by group name; `offset` and `limit` page the result.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Inspect;
    list_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"group", {{"type", "string"}, {"description", "Optional group filter (e.g. App, Project, Plates, Presets, Catalog)."}}},
             {"offset", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based start offset. Default 0."}}},
             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 200}, {"description", "Maximum items to return. Default 50."}}},
         }},
    };
    list_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string group  = args.value("group", std::string{});
        const std::size_t offset = args.value("offset", std::size_t{0});
        const std::size_t limit  = args.value("limit", std::size_t{50});

        const auto& catalog_ref = NativeCommands::instance();
        std::vector<json> items;
        auto push_cmd = [&](const Automation::NativeCommand& cmd) {
            if (!group.empty() && cmd.group != group)
                return;
            items.push_back(json{
                {"name", cmd.key},
                {"title", cmd.title},
                {"group", cmd.group},
                {"description", cmd.description},
                {"listed", cmd.listed},
                {"read_only", cmd.read_only},
            });
        };

        for (const auto& cmd : catalog_ref.commands())
            push_cmd(cmd);
        for (const auto& cmd : catalog_ref.source_commands()) {
            if (cmd)
                push_cmd(*cmd);
        }

        const std::size_t total = items.size();
        json              paged = json::array();
        for (std::size_t i = offset; i < total && paged.size() < limit; ++i)
            paged.push_back(std::move(items[i]));

        return Automation::ToolResult::ok({{"items", std::move(paged)}, {"offset", offset}, {"total", total}});
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand desc_cmd;
    desc_cmd.key         = "tool_describe";
    desc_cmd.title       = "Describe a tool";
    desc_cmd.group       = "Catalog";
    desc_cmd.description = "Return full metadata, input_schema, guard, and access labels for a named tool.";
    desc_cmd.listed      = true;
    desc_cmd.read_only   = true;
    desc_cmd.idempotent  = true;
    desc_cmd.guard       = Automation::CommandGuard::Inspect;
    desc_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"name"})},
        {"properties",
         {
             {"name", {{"type", "string"}, {"minLength", 1}, {"description", "Tool name from tool_list."}}},
         }},
    };
    desc_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string name = args.at("name").get<std::string>();
        const auto&       cat  = NativeCommands::instance();
        const auto        cmd  = cat.lookup(name);
        if (!cmd) {
            return Automation::ToolResult::error(
                cat.unknown_command(name, true),
                {{"code", "unknown_tool"}, {"did_you_mean", cat.similar(name)}});
        }
        return Automation::ToolResult::ok(Automation::command_reference(*cmd));
    };
    catalog.add(std::move(desc_cmd));

    Automation::NativeCommand call_cmd;
    call_cmd.key         = "tool_call";
    call_cmd.title       = "Call an unlisted tool";
    call_cmd.group       = "Catalog";
    call_cmd.description = "Invoke any tool by name (including unlisted or plugin-registered tools) with an `arguments` object.";
    call_cmd.listed      = true;
    call_cmd.guard       = Automation::CommandGuard::Recover;
    call_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"name"})},
        {"properties",
         {
             {"name", {{"type", "string"}, {"minLength", 1}, {"description", "Tool name from tool_list."}}},
             {"arguments", {{"type", "object"}, {"description", "JSON arguments matching the tool's input_schema."}}},
         }},
    };
    call_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string name = args.at("name").get<std::string>();
        if (name == "tool_call")
            return Automation::ToolResult::error("tool_call cannot recursively invoke itself", {{"code", "invalid_arguments"}});
        AutomationRuntime* rt = wxGetApp().automation_runtime();
        if (rt == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");
        const json sub_args = args.contains("arguments") && args["arguments"].is_object() ? args["arguments"] : json::object();
        return rt->core().call(name, sub_args, {"agent", "tool_call", args});
    };
    catalog.add(std::move(call_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
