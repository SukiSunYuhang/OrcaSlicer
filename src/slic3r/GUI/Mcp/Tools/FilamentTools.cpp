#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/ai_assistant/AIModelTools.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/AIModelTools.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/FilamentOps.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json serialize_filament_list(const Ops::FilamentListResult& res)
{
    json items = json::array();
    for (const Ops::FilamentSlotInfo& f : res.filaments) {
        items.push_back(json{
            {"slot", f.slot},
            {"preset", f.preset},
            {"colour", f.colour},
            {"type", f.type},
            {"vendor", f.vendor},
        });
    }
    return json{
        {"count", res.count},
        {"flush_multiplier", res.flush_multiplier},
        {"flush_volumes_matrix", res.flush_volumes_matrix},
        {"filaments", std::move(items)},
    };
}

} // namespace

void register_filament_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "filament_list";
    list_cmd.title       = "List filament slots";
    list_cmd.group       = "Filament";
    list_cmd.description = "List active 1-based filament slots with preset, hex colour, material type, vendor, flushing volumes, and Snapmaker mixed_filaments recipes.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Inspect;
    list_cmd.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_filaments();
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = serialize_filament_list(res.value());
            if (Plater* plater = wxGetApp().plater()) {
                try {
                    const auto mctx = ai_model_context(*plater, false);
                    if (mctx.data.contains("mixed_filaments"))
                        out["mixed_filaments"] = mctx.data["mixed_filaments"];
                } catch (...) {
                }
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand add_cmd;
    add_cmd.key         = "filament_add";
    add_cmd.title       = "Add a filament slot";
    add_cmd.group       = "Filament";
    add_cmd.description = "Append a new filament slot, optionally binding a named filament preset and #RRGGBB hex colour.";
    add_cmd.listed      = true;
    add_cmd.guard       = Automation::CommandGuard::Mutate;
    add_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"preset", {{"type", "string"}, {"description", "Optional filament preset display label or internal name to bind."}}},
             {"colour", {{"type", "string"}, {"description", "Optional hex colour (#RRGGBB)."}}},
         }},
    };
    add_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<std::string> preset =
            args.contains("preset") && args["preset"].is_string() ? std::optional<std::string>(args["preset"].get<std::string>()) : std::nullopt;
        const std::optional<std::string> colour =
            args.contains("colour") && args["colour"].is_string() ? std::optional<std::string>(args["colour"].get<std::string>()) : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::add_filament(preset, colour);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = serialize_filament_list(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(add_cmd));

    Automation::NativeCommand del_cmd;
    del_cmd.key         = "filament_delete";
    del_cmd.title       = "Delete a filament slot";
    del_cmd.group       = "Filament";
    del_cmd.description = "Remove a 1-based filament slot. Refuses if only one slot remains.";
    del_cmd.listed      = true;
    del_cmd.destructive = true;
    del_cmd.guard       = Automation::CommandGuard::Mutate;
    del_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"filament_slot"})},
        {"properties", {{"filament_slot", {{"type", "integer"}, {"minimum", 1}, {"description", "1-based filament slot index to remove."}}}}},
    };
    del_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int slot = args.at("filament_slot").get<int>();
        json      out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::delete_filament(slot);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = serialize_filament_list(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(del_cmd));

    Automation::NativeCommand col_cmd;
    col_cmd.key         = "filament_set_colour";
    col_cmd.title       = "Set filament slot colour";
    col_cmd.group       = "Filament";
    col_cmd.description = "Set the #RRGGBB display colour for a 1-based filament slot.";
    col_cmd.listed      = true;
    col_cmd.guard       = Automation::CommandGuard::Mutate;
    col_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"filament_slot", "colour"})},
        {"properties",
         {
             {"filament_slot", {{"type", "integer"}, {"minimum", 1}, {"description", "1-based filament slot index."}}},
             {"colour", {{"type", "string"}, {"minLength", 7}, {"maxLength", 7}, {"description", "Hex colour string #RRGGBB."}}},
         }},
    };
    col_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int         slot   = args.at("filament_slot").get<int>();
        const std::string colour = args.at("colour").get<std::string>();
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_filament_colour(slot, colour);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"slot", res.value().slot},
                {"preset", res.value().preset},
                {"colour", res.value().colour},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(col_cmd));

    Automation::NativeCommand flush_cmd;
    flush_cmd.key         = "filament_set_flushing";
    flush_cmd.title       = "Configure filament flushing volumes";
    flush_cmd.group       = "Filament";
    flush_cmd.description = "Set the project flush_multiplier and/or N*N flush_volumes_matrix (in mm^3) for multi-filament tool changes.";
    flush_cmd.listed      = true;
    flush_cmd.guard       = Automation::CommandGuard::Mutate;
    flush_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"flush_multiplier", {{"type", "number"}, {"minimum", 0.0}, {"maximum", 3.0}, {"description", "Global flushing multiplier (0.0..3.0)."}}},
             {"flush_volumes_matrix",
              {{"type", "array"}, {"items", {{"type", "number"}, {"minimum", 0.0}}}, {"description", "Flattened N*N matrix of flush volumes."}}},
         }},
    };
    flush_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<double> mult =
            args.contains("flush_multiplier") ? std::optional<double>(args["flush_multiplier"].get<double>()) : std::nullopt;
        std::optional<std::vector<double>> matrix;
        if (args.contains("flush_volumes_matrix") && args["flush_volumes_matrix"].is_array()) {
            std::vector<double> vals;
            for (const auto& v : args["flush_volumes_matrix"]) {
                if (!v.is_number())
                    return Automation::ToolResult::error("flush_volumes_matrix entries must be numbers", {{"code", "invalid_arguments"}});
                vals.push_back(v.get<double>());
            }
            matrix = std::move(vals);
        }
        if (!mult && !matrix)
            return Automation::ToolResult::error("Provide flush_multiplier and/or flush_volumes_matrix", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_flushing_volumes(mult, matrix);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = serialize_filament_list(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(flush_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
