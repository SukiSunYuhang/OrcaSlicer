#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/PlateOps.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <optional>
#include <thread>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

void register_plate_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "plate_list";
    list_cmd.title       = "List build plates";
    list_cmd.group       = "Plate";
    list_cmd.description = "List all build plates in the current project with their active status, object counts, and slicing state.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Inspect;
    list_cmd.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_plates();
            if (!res)
                throw refusal_to_failure(res.refusal());
            json items = json::array();
            for (const Ops::PlateInfo& p : res.value().plates) {
                items.push_back(json{
                    {"index", p.index},
                    {"name", p.name},
                    {"object_count", p.object_count},
                    {"empty", p.empty},
                    {"can_slice", p.can_slice},
                    {"sliced", p.sliced},
                    {"has_gcode", p.has_gcode},
                });
            }
            out = json{
                {"current_plate", res.value().current_plate},
                {"plate_count", res.value().plate_count},
                {"plates", std::move(items)},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand arrange_cmd;
    arrange_cmd.key         = "plate_arrange";
    arrange_cmd.title       = "Arrange objects on plate";
    arrange_cmd.group       = "Plate";
    arrange_cmd.description = "Run automatic plate arrangement on the active (or selected) plate and optionally wait for completion.";
    arrange_cmd.listed      = true;
    arrange_cmd.guard       = Automation::CommandGuard::Mutate;
    arrange_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index to select first."}}},
             {"wait", {{"type", "boolean"}, {"description", "Wait for arrange worker to become idle. Default true."}}},
             {"timeout_s", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 300}, {"description", "Timeout in seconds when waiting. Default 60."}}},
         }},
    };
    arrange_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool               wait      = args.value("wait", true);
        const double             timeout_s = args.value("timeout_s", 60.0);
        const std::optional<int> req_plate =
            args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        int plate_idx = -1;

        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::start_plate_arrange(req_plate);
            if (!res)
                throw refusal_to_failure(res.refusal());
            plate_idx = res.value();
        });

        bool idle = false;
        if (wait) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<long long>(timeout_s * 1000.0));
            while (!ctx.is_cancelled()) {
                ctx.run_ui(Automation::CommandGuard::Inspect, [&] { idle = Ops::is_ui_worker_idle(); });
                if (idle || std::chrono::steady_clock::now() >= deadline)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (ctx.is_cancelled())
                return Automation::ToolResult::error("Cancelled while waiting for plate_arrange", {{"code", "cancelled"}});
            if (!idle)
                return Automation::ToolResult::error("Timed out waiting for arrange job", {{"code", "timeout"}, {"plate_index", plate_idx}});
        } else {
            ctx.run_ui(Automation::CommandGuard::Inspect, [&] { idle = Ops::is_ui_worker_idle(); });
        }

        return Automation::ToolResult::ok({{"arranged", true}, {"plate_index", plate_idx}, {"idle", idle}});
    };
    catalog.add(std::move(arrange_cmd));

    Automation::NativeCommand slice_cmd;
    slice_cmd.key         = "plate_slice";
    slice_cmd.title       = "Slice plate";
    slice_cmd.group       = "Plate";
    slice_cmd.description = "Trigger slicing on the active (or specified) plate, wait for completion by default, and return slice summary statistics.";
    slice_cmd.listed      = true;
    slice_cmd.guard       = Automation::CommandGuard::Mutate;
    slice_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index to select first."}}},
             {"wait", {{"type", "boolean"}, {"description", "Wait for slicing to complete. Default true."}}},
             {"timeout_s", {{"type", "number"}, {"minimum", 1.0}, {"maximum", 600}, {"description", "Timeout in seconds when waiting. Default 120."}}},
         }},
    };
    slice_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool               wait      = args.value("wait", true);
        const double             timeout_s = args.value("timeout_s", 120.0);
        const std::optional<int> req_plate =
            args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        int plate_idx = -1;

        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::start_plate_slice(req_plate, /*require_can_slice=*/true);
            if (!res)
                throw refusal_to_failure(res.refusal());
            plate_idx = res.value();
        });

        if (!wait)
            return Automation::ToolResult::ok({{"started", true}, {"plate_index", plate_idx}, {"sliced", false}});

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<long long>(timeout_s * 1000.0));
        bool       done     = false;
        while (!ctx.is_cancelled()) {
            ctx.run_ui(Automation::CommandGuard::Inspect, [&] { done = Ops::is_slicing_finished(); });
            if (done || std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        if (ctx.is_cancelled())
            return Automation::ToolResult::error("Cancelled while waiting for plate_slice", {{"code", "cancelled"}});
        if (!done)
            return Automation::ToolResult::error("Timed out waiting for slicing to finish", {{"code", "timeout"}, {"plate_index", plate_idx}});

        json summary;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::read_plate_slice_summary(plate_idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const Ops::PlateSliceSummary& s = res.value();
            summary                         = json{
                {"plate_index", s.plate_index},
                {"sliced", s.sliced},
                {"has_gcode", s.has_gcode},
                {"gcode_file", s.gcode_file},
            };
            if (s.has_stats) {
                summary["estimated_time_s"]       = s.estimated_time_s;
                summary["layer_count"]            = s.layer_count;
                summary["total_filament_changes"] = s.total_filament_changes;
                summary["toolpath_outside"]       = s.toolpath_outside;
                summary["warning_count"]          = s.warning_count;
                json warnings_json                = json::array();
                for (const Ops::PlateSliceWarning& w : s.warnings) {
                    json item{
                        {"level", w.level},
                        {"severity", w.severity},
                        {"error_code", w.error_code},
                        {"message", w.message},
                    };
                    if (!w.params.empty())
                        item["params"] = w.params;
                    warnings_json.push_back(std::move(item));
                }
                summary["warnings"] = std::move(warnings_json);
            }
        });

        if (!summary.value("sliced", false))
            return Automation::ToolResult::error("Slicing finished without a valid slice result", std::move(summary));

        return Automation::ToolResult::ok(std::move(summary));
    };
    catalog.add(std::move(slice_cmd));

    Automation::NativeCommand add_cmd;
    add_cmd.key         = "plate_add";
    add_cmd.title       = "Add build plate";
    add_cmd.group       = "Plate";
    add_cmd.description = "Create a new build plate in the project and select it.";
    add_cmd.listed      = true;
    add_cmd.guard       = Automation::CommandGuard::Mutate;
    add_cmd.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::add_plate();
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"plate_index", res.value().plate_index}, {"plate_count", res.value().plate_count},
                       {"current_plate", res.value().current_plate}, {"name", res.value().name}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(add_cmd));

    Automation::NativeCommand del_cmd;
    del_cmd.key         = "plate_delete";
    del_cmd.title       = "Delete build plate";
    del_cmd.group       = "Plate";
    del_cmd.description = "Delete the specified build plate (0-based index). Refuses if only one plate remains.";
    del_cmd.listed      = true;
    del_cmd.destructive = true;
    del_cmd.guard       = Automation::CommandGuard::Mutate;
    del_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"plate_index"})},
        {"properties", {{"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based plate index to delete."}}}}},
    };
    del_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int idx = args.at("plate_index").get<int>();
        json      out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::delete_plate(idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"deleted_plate", idx}, {"plate_count", res.value().plate_count}, {"current_plate", res.value().current_plate}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(del_cmd));

    Automation::NativeCommand sel_cmd;
    sel_cmd.key         = "plate_select";
    sel_cmd.title       = "Select active build plate";
    sel_cmd.group       = "Plate";
    sel_cmd.description = "Switch the active build plate by 0-based plate_index.";
    sel_cmd.listed      = true;
    sel_cmd.guard       = Automation::CommandGuard::Mutate;
    sel_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"plate_index"})},
        {"properties", {{"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based plate index to activate."}}}}},
    };
    sel_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int idx = args.at("plate_index").get<int>();
        json      out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::select_plate(idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"current_plate", res.value().current_plate}, {"plate_count", res.value().plate_count}, {"name", res.value().name}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(sel_cmd));

    Automation::NativeCommand clear_cmd;
    clear_cmd.key         = "plate_clear";
    clear_cmd.title       = "Clear objects on build plate";
    clear_cmd.group       = "Plate";
    clear_cmd.description = "Remove all object instances from the active or specified build plate without deleting the plate itself.";
    clear_cmd.listed      = true;
    clear_cmd.destructive = true;
    clear_cmd.guard       = Automation::CommandGuard::Mutate;
    clear_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index. Default: active plate."}}}}},
    };
    clear_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<int> idx = args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        json                     out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::clear_plate(idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"cleared", true}, {"plate_index", res.value().plate_index}, {"plate_count", res.value().plate_count}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(clear_cmd));

    Automation::NativeCommand get_settings_cmd;
    get_settings_cmd.key         = "plate_get_settings";
    get_settings_cmd.title       = "Get build plate settings";
    get_settings_cmd.group       = "Plate";
    get_settings_cmd.description = "Read per-plate settings: name, bed_type, locked, and spiral_mode.";
    get_settings_cmd.listed      = true;
    get_settings_cmd.read_only   = true;
    get_settings_cmd.idempotent  = true;
    get_settings_cmd.guard       = Automation::CommandGuard::Inspect;
    get_settings_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index. Default: active plate."}}}}},
    };
    get_settings_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<int> idx = args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        json                     out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::get_plate_settings(idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"plate_index", res.value().plate_index},
                {"name", res.value().name},
                {"bed_type", res.value().bed_type},
                {"locked", res.value().locked},
                {"spiral_mode", res.value().spiral_mode},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(get_settings_cmd));

    Automation::NativeCommand set_settings_cmd;
    set_settings_cmd.key         = "plate_set_settings";
    set_settings_cmd.title       = "Update build plate settings";
    set_settings_cmd.group       = "Plate";
    set_settings_cmd.description = "Update per-plate settings: name, bed_type (e.g. 'Textured PEI Plate', 'Cool Plate'), locked, and/or spiral_mode.";
    set_settings_cmd.listed      = true;
    set_settings_cmd.guard       = Automation::CommandGuard::Mutate;
    set_settings_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index. Default: active plate."}}},
             {"name", {{"type", "string"}, {"description", "New display name for the plate."}}},
             {"bed_type", {{"type", "string"}, {"description", "Bed plate type (e.g. 'Default Plate', 'Textured PEI Plate', 'Cool Plate', 'High Temp Plate', 'Supertack Plate')."}}},
             {"locked", {{"type", "boolean"}, {"description", "Lock or unlock the plate."}}},
             {"spiral_mode", {{"type", "boolean"}, {"description", "Enable or disable per-plate spiral vase mode."}}},
         }},
    };
    set_settings_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<int> idx = args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        const std::optional<std::string> name =
            args.contains("name") && args["name"].is_string() ? std::optional<std::string>(args["name"].get<std::string>()) : std::nullopt;
        const std::optional<std::string> bed_type =
            args.contains("bed_type") && args["bed_type"].is_string() ? std::optional<std::string>(args["bed_type"].get<std::string>()) : std::nullopt;
        const std::optional<bool> locked = args.contains("locked") ? std::optional<bool>(args["locked"].get<bool>()) : std::nullopt;
        const std::optional<bool> spiral = args.contains("spiral_mode") ? std::optional<bool>(args["spiral_mode"].get<bool>()) : std::nullopt;
        if (!name && !bed_type && !locked && !spiral)
            return Automation::ToolResult::error("Provide at least one setting (name, bed_type, locked, or spiral_mode)", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_plate_settings(idx, name, bed_type, locked, spiral);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"plate_index", res.value().plate_index},
                {"name", res.value().name},
                {"bed_type", res.value().bed_type},
                {"locked", res.value().locked},
                {"spiral_mode", res.value().spiral_mode},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(set_settings_cmd));

    Automation::NativeCommand stats_cmd;
    stats_cmd.key         = "plate_slice_stats";
    stats_cmd.title       = "Inspect plate slice statistics";
    stats_cmd.group       = "Plate";
    stats_cmd.description = "Read detailed slicing statistics, warnings, and per-extruder volume breakdown for an already-sliced plate without re-slicing.";
    stats_cmd.listed      = true;
    stats_cmd.read_only   = true;
    stats_cmd.idempotent  = true;
    stats_cmd.guard       = Automation::CommandGuard::Inspect;
    stats_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index. Default: active plate."}}}}},
    };
    stats_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<int> req_plate =
            args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto list_res = Ops::list_plates();
            if (!list_res)
                throw refusal_to_failure(list_res.refusal());
            const int target = req_plate.value_or(list_res.value().current_plate);
            auto      res    = Ops::read_plate_slice_summary(target);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const Ops::PlateSliceSummary& s = res.value();
            out                             = json{
                {"plate_index", s.plate_index},
                {"sliced", s.sliced},
                {"has_gcode", s.has_gcode},
                {"gcode_file", s.gcode_file},
                {"has_stats", s.has_stats},
                {"estimated_time_s", s.estimated_time_s},
                {"layer_count", s.layer_count},
                {"total_filament_changes", s.total_filament_changes},
                {"toolpath_outside", s.toolpath_outside},
                {"warning_count", s.warning_count},
            };
            json warnings_json = json::array();
            for (const Ops::PlateSliceWarning& w : s.warnings) {
                json item{{"level", w.level}, {"severity", w.severity}, {"error_code", w.error_code}, {"message", w.message}};
                if (!w.params.empty())
                    item["params"] = w.params;
                warnings_json.push_back(std::move(item));
            }
            json ext_json = json::array();
            for (const Ops::PlateExtruderStats& e : s.extruders) {
                ext_json.push_back(json{
                    {"extruder", e.extruder},
                    {"model_volume_cm3", e.model_volume_cm3},
                    {"wipe_volume_cm3", e.wipe_volume_cm3},
                    {"support_volume_cm3", e.support_volume_cm3},
                    {"total_volume_cm3", e.total_volume_cm3},
                    {"flush_volume_cm3", e.flush_volume_cm3},
                });
            }
            out["warnings"]  = std::move(warnings_json);
            out["extruders"] = std::move(ext_json);
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(stats_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
