#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/calib.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/IMSlider.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/PlateOps.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

const char* custom_gcode_type_name(CustomGCode::Type type)
{
    switch (type) {
    case CustomGCode::PausePrint: return "pause";
    case CustomGCode::Custom: return "custom";
    case CustomGCode::Template: return "template";
    case CustomGCode::ToolChange: return "change_filament";
    case CustomGCode::ColorChange: return "color_change";
    default: return "unknown";
    }
}

CustomGCode::Type custom_gcode_type_from_name(const std::string& name)
{
    for (const CustomGCode::Type type :
         {CustomGCode::PausePrint, CustomGCode::Custom, CustomGCode::Template, CustomGCode::ToolChange, CustomGCode::ColorChange}) {
        if (name == custom_gcode_type_name(type))
            return type;
    }
    return CustomGCode::Unknown;
}

std::vector<double> plate_layer_zs_for(Plater& plater, int plate_index)
{
    PartPlateList& plates = plater.get_partplate_list();
    if (plate_index < 0 || plate_index >= plates.get_plate_count())
        return {};
    if (GLCanvas3D* preview = plater.get_preview_canvas3D();
        preview != nullptr && plate_index == plates.get_curr_plate_index()) {
        const auto& preview_zs = preview->get_gcode_layers_zs();
        if (!preview_zs.empty())
            return preview_zs;
    }
    PartPlate* plate = plates.get_plate(plate_index);
    if (plate == nullptr || !plate->is_slice_result_valid())
        return {};
    const GCodeProcessorResult* gcode = plate->get_slice_result();
    if (gcode == nullptr)
        return {};
    std::vector<double> zs;
    for (const auto& move : gcode->moves) {
        if (move.type == EMoveType::Extrude && move.width > 0.f && move.height > 0.f) {
            const double z = static_cast<double>(move.position[2]);
            if (zs.empty() || z > zs.back() + 1e-4)
                zs.push_back(z);
        }
    }
    return zs;
}

json serialize_layer_gcodes(const CustomGCode::Info& codes, const std::vector<double>& zs)
{
    std::vector<CustomGCode::Item> items = codes.gcodes;
    std::stable_sort(items.begin(), items.end());
    json out = json::array();
    for (const CustomGCode::Item& item : items) {
        json code{
            {"z", std::round(item.print_z * 1000.0) / 1000.0},
            {"type", custom_gcode_type_name(item.type)},
        };
        if (!zs.empty()) {
            const auto layer_it = std::lower_bound(zs.begin(), zs.end(), item.print_z - epsilon());
            if (layer_it != zs.end())
                code["layer"] = static_cast<int>(layer_it - zs.begin()) + 1;
        }
        const bool is_change = item.type == CustomGCode::ToolChange || item.type == CustomGCode::ColorChange;
        if (is_change && item.extruder > 0)
            code["filament"] = item.extruder;
        if (is_change && !item.color.empty())
            code["color"] = item.color;
        if (item.type == CustomGCode::Custom && !item.extra.empty())
            code["gcode"] = item.extra;
        out.push_back(std::move(code));
    }
    return out;
}

bool preview_holds_plate_slider(Plater& plater, int plate_index)
{
    PartPlateList& plates  = plater.get_partplate_list();
    GLCanvas3D*    preview = plater.get_preview_canvas3D();
    if (preview == nullptr || plate_index != plates.get_curr_plate_index() || !plater.is_preview_shown())
        return false;
    GCodeViewer& viewer = preview->get_gcode_viewer();
    IMSlider*    slider = viewer.get_layers_slider();
    return viewer.has_data() && slider != nullptr && !preview->get_gcode_layers_zs().empty() &&
           slider->GetMaxValue() + 1 == static_cast<int>(preview->get_gcode_layers_zs().size());
}

json calib_result_keys_for(CalibMode mode)
{
    switch (mode) {
    case CalibMode::Calib_Temp_Tower:
        return {{"type", "filament"}, {"keys", json::array({"nozzle_temperature", "nozzle_temperature_initial_layer"})}};
    case CalibMode::Calib_Vol_speed_Tower:
        return {{"type", "filament"}, {"keys", json::array({"filament_max_volumetric_speed"})}};
    case CalibMode::Calib_PA_Tower:
    case CalibMode::Calib_PA_Line:
        return {{"type", "filament"}, {"keys", json::array({"enable_pressure_advance", "pressure_advance"})}};
    case CalibMode::Calib_PA_Pattern:
        return {{"type", "filament"},
                {"keys", json::array({"enable_pressure_advance", "pressure_advance", "adaptive_pressure_advance", "adaptive_pressure_advance_model"})}};
    case CalibMode::Calib_Flow_Rate:
        return {{"type", "filament"}, {"keys", json::array({"filament_flow_ratio"})}};
    case CalibMode::Calib_Retraction_tower:
        return {{"type", "filament"}, {"keys", json::array({"filament_retraction_length"})}};
    case CalibMode::Calib_VFA_Tower:
        return {{"type", "printer"}, {"keys", json::array({"resonance_avoidance", "min_resonance_avoidance_speed", "max_resonance_avoidance_speed"})}};
    case CalibMode::Calib_Junction_Deviation:
        return {{"type", "printer"}, {"keys", json::array({"default_junction_deviation"})}};
    default:
        return {{"type", "printer"},
                {"keys", json::array({"input_shaping_type", "input_shaping_freq_x", "input_shaping_freq_y", "input_shaping_damp_x", "input_shaping_damp_y"})}};
    }
}

} // namespace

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
                json entry{
                    {"index", p.index},
                    {"name", p.name},
                    {"object_count", p.object_count},
                    {"empty", p.empty},
                    {"can_slice", p.can_slice},
                    {"sliced", p.sliced},
                    {"has_gcode", p.has_gcode},
                };
                if (Plater* plater = wxGetApp().plater()) {
                    const auto it = plater->model().plates_custom_gcodes.find(p.index);
                    entry["layer_gcode_count"] = (it != plater->model().plates_custom_gcodes.end()) ? it->second.gcodes.size() : 0;
                }
                items.push_back(std::move(entry));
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

    Automation::NativeCommand get_custom_gcode_cmd;
    get_custom_gcode_cmd.key         = "plate_get_custom_gcode";
    get_custom_gcode_cmd.title       = "Get plate custom layer G-code";
    get_custom_gcode_cmd.group       = "Plate";
    get_custom_gcode_cmd.description = "Inspect per-layer pauses, custom G-code, templates, and filament changes stored on a build plate.";
    get_custom_gcode_cmd.listed      = true;
    get_custom_gcode_cmd.read_only   = true;
    get_custom_gcode_cmd.idempotent  = true;
    get_custom_gcode_cmd.guard       = Automation::CommandGuard::Inspect;
    get_custom_gcode_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index. Default: active plate."}}},
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Alias for plate index."}}},
         }},
    };
    get_custom_gcode_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Main window plater is not available", {{"code", "no_plater"}});
            PartPlateList& plates = plater->get_partplate_list();
            const int      idx    = args.contains("plate") ? args["plate"].get<int>()
                                                           : args.value("plate_index", plates.get_curr_plate_index());
            if (idx < 0 || idx >= plates.get_plate_count())
                throw Automation::ToolFailure("Plate index out of range", {{"code", "invalid_plate_index"}});

            const auto                it    = plater->model().plates_custom_gcodes.find(idx);
            const std::vector<double> zs    = plate_layer_zs_for(*plater, idx);
            const CustomGCode::Info   empty;
            out = json{
                {"plate_index", idx},
                {"plate", idx},
                {"layer_count", zs.size()},
                {"layer_gcode", serialize_layer_gcodes(it != plater->model().plates_custom_gcodes.end() ? it->second : empty, zs)},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(get_custom_gcode_cmd));

    Automation::NativeCommand set_custom_gcode_cmd;
    set_custom_gcode_cmd.key         = "plate_set_custom_gcode";
    set_custom_gcode_cmd.title       = "Set plate custom layer G-code";
    set_custom_gcode_cmd.group       = "Plate";
    set_custom_gcode_cmd.description = "Add, replace, remove, or clear pauses, custom G-code, templates, or filament changes at specific layers/Z heights of a sliced FFF plate.";
    set_custom_gcode_cmd.listed      = true;
    set_custom_gcode_cmd.guard       = Automation::CommandGuard::Mutate;
    const json layer_prop            = {{"type", "integer"}, {"minimum", 1}, {"description", "1-based layer number."}};
    const json z_prop                = {{"type", "number"}, {"minimum", 0}, {"description", "Layer Z height in mm."}};
    set_custom_gcode_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index. Default: active plate."}}},
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Alias for plate index."}}},
             {"clear", {{"type", "boolean"}, {"description", "Clear all existing layer codes on the plate before adding new ones."}}},
             {"remove",
              {{"type", "array"},
               {"description", "Entries to remove by 1-based layer or Z height."},
               {"items", {{"type", "object"}, {"properties", {{"layer", layer_prop}, {"z", z_prop}}}}}}},
             {"add",
              {{"type", "array"},
               {"description", "Entries to add/replace by 1-based layer or Z height."},
               {"items",
                {{"type", "object"},
                 {"required", json::array({"type"})},
                 {"properties",
                  {
                      {"layer", layer_prop},
                      {"z", z_prop},
                      {"type", {{"type", "string"}, {"enum", json::array({"pause", "custom", "template", "change_filament"})}}},
                      {"filament", {{"type", "integer"}, {"minimum", 1}, {"description", "1-based filament slot for change_filament."}}},
                      {"gcode", {{"type", "string"}, {"description", "Custom G-code payload (1..1023 bytes) for type=custom."}}},
                  }}}}}},
         }},
    };
    set_custom_gcode_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Main window plater is not available", {{"code", "no_plater"}});
            if (plater->printer_technology() != ptFFF || plater->only_gcode_mode())
                throw Automation::ToolFailure("Layer G-codes are only supported on FFF project plates", {{"code", "unsupported_mode"}});
            const bool has_clear  = args.value("clear", false);
            const json remove_arr = args.value("remove", json::array());
            const json add_arr    = args.value("add", json::array());
            if (!has_clear && remove_arr.empty() && add_arr.empty())
                throw Automation::ToolFailure("Give at least one of 'add', 'remove', or 'clear=true'", {{"code", "invalid_arguments"}});
            if (plater->is_background_process_slicing() || plater->is_background_process_update_scheduled())
                throw Automation::ToolFailure("Slicing is in progress; wait for completion first", {{"code", "slicing_busy"}});

            PartPlateList& plates = plater->get_partplate_list();
            const int      idx    = args.contains("plate") ? args["plate"].get<int>()
                                                           : args.value("plate_index", plates.get_curr_plate_index());
            if (idx < 0 || idx >= plates.get_plate_count())
                throw Automation::ToolFailure("Plate index out of range", {{"code", "invalid_plate_index"}});
            PartPlate* plate = plates.get_plate(idx);
            if (plate == nullptr || !plate->has_printable_instances())
                throw Automation::ToolFailure("Plate has no printable instances", {{"code", "plate_empty"}});
            if (plate->get_real_print_seq() == PrintSequence::ByObject)
                throw Automation::ToolFailure("Sequential by-object plates do not support layer G-codes", {{"code", "by_object_unsupported"}});

            const std::vector<double> zs = plate_layer_zs_for(*plater, idx);
            if (zs.empty() && (!remove_arr.empty() || !add_arr.empty())) {
                throw Automation::ToolFailure("Plate has no sliced layers; slice the plate first", {{"code", "not_sliced"}});
            }

            const auto resolve_z = [&](const json& item) -> std::pair<double, int> {
                const bool by_layer = item.contains("layer");
                const bool by_z     = item.contains("z");
                if (by_layer == by_z)
                    throw Automation::ToolFailure("Specify exactly one of 'layer' or 'z' for each entry", {{"code", "invalid_arguments"}});
                if (by_layer) {
                    const int layer = item.at("layer").get<int>();
                    if (layer < 1 || layer > static_cast<int>(zs.size()))
                        throw Automation::ToolFailure("layer must be between 1 and " + std::to_string(zs.size()), {{"code", "invalid_layer"}});
                    return {zs[static_cast<std::size_t>(layer - 1)], layer - 1};
                }
                const double z  = item.at("z").get<double>();
                const auto   it = std::lower_bound(zs.begin(), zs.end(), z - epsilon());
                if (it == zs.end())
                    throw Automation::ToolFailure("z exceeds top layer height", {{"code", "invalid_z"}});
                return {*it, static_cast<int>(it - zs.begin())};
            };

            const PresetBundle&       bundle       = *wxGetApp().preset_bundle;
            const DynamicPrintConfig& printer_cfg  = bundle.printers.get_edited_preset().config;
            const bool                has_template = !printer_cfg.opt_string("template_custom_gcode").empty();
            const int                 filament_cnt = static_cast<int>(plater->get_extruder_colors_from_plater_config().size());

            CustomGCode::Info working;
            if (!has_clear) {
                const auto existing_it = plater->model().plates_custom_gcodes.find(idx);
                if (existing_it != plater->model().plates_custom_gcodes.end())
                    working = existing_it->second;
            }
            if (working.mode == CustomGCode::Mode::Undef)
                working.mode = filament_cnt > 1 ? CustomGCode::Mode::MultiExtruder : CustomGCode::Mode::SingleExtruder;

            const auto find_by_z = [&](double target_z) {
                return std::find_if(working.gcodes.begin(), working.gcodes.end(),
                                    [target_z](const CustomGCode::Item& item) { return std::abs(item.print_z - target_z) <= epsilon(); });
            };

            bool changed = has_clear && plater->model().plates_custom_gcodes.find(idx) != plater->model().plates_custom_gcodes.end() &&
                           !plater->model().plates_custom_gcodes.at(idx).gcodes.empty();

            for (const json& item : remove_arr) {
                const auto [target_z, tick] = resolve_z(item);
                const auto it               = find_by_z(target_z);
                if (it == working.gcodes.end())
                    throw Automation::ToolFailure("No layer code found at layer " + std::to_string(tick + 1), {{"code", "code_not_found"}});
                working.gcodes.erase(it);
                changed = true;
            }

            std::set<int> added_ticks;
            bool          pause_added_without_gcode = false;
            for (const json& item : add_arr) {
                const auto [target_z, tick]  = resolve_z(item);
                const CustomGCode::Type type = custom_gcode_type_from_name(item.at("type").get<std::string>());
                if (type == CustomGCode::Unknown || type == CustomGCode::ColorChange)
                    throw Automation::ToolFailure("type must be pause, custom, template, or change_filament", {{"code", "invalid_arguments"}});
                if (!added_ticks.insert(tick).second)
                    throw Automation::ToolFailure("Duplicate add entry for layer " + std::to_string(tick + 1), {{"code", "invalid_arguments"}});

                CustomGCode::Item entry;
                entry.print_z  = target_z;
                entry.type     = type;
                entry.extruder = 1;
                if (type == CustomGCode::Custom) {
                    if (!item.contains("gcode") || !item["gcode"].is_string())
                        throw Automation::ToolFailure("type='custom' requires 'gcode'", {{"code", "invalid_arguments"}});
                    entry.extra = item["gcode"].get<std::string>();
                    if (entry.extra.empty() || entry.extra.size() > 1023)
                        throw Automation::ToolFailure("gcode must be 1..1023 bytes", {{"code", "invalid_arguments"}});
                } else if (type == CustomGCode::Template) {
                    if (!has_template)
                        throw Automation::ToolFailure("Printer template_custom_gcode is empty", {{"code", "missing_template"}});
                } else if (type == CustomGCode::ToolChange) {
                    if (filament_cnt < 2)
                        throw Automation::ToolFailure("change_filament requires at least 2 filament slots", {{"code", "insufficient_filaments"}});
                    const int slot = item.value("filament", 0);
                    if (slot < 1 || slot > filament_cnt)
                        throw Automation::ToolFailure("filament must be 1.." + std::to_string(filament_cnt), {{"code", "invalid_filament"}});
                    entry.extruder = slot;
                    const auto colors = plater->get_extruder_colors_from_plater_config();
                    if (slot - 1 < static_cast<int>(colors.size()))
                        entry.color = colors[static_cast<std::size_t>(slot - 1)];
                } else if (type == CustomGCode::PausePrint) {
                    if (printer_cfg.opt_string("machine_pause_gcode").empty())
                        pause_added_without_gcode = true;
                }

                const auto existing = find_by_z(target_z);
                if (existing != working.gcodes.end()) {
                    if (existing->type != type) {
                        throw Automation::ToolFailure(
                            "Layer " + std::to_string(tick + 1) + " already has a " + custom_gcode_type_name(existing->type) + " code; remove it first",
                            {{"code", "code_conflict"}});
                    }
                    *existing = std::move(entry);
                } else {
                    working.gcodes.push_back(std::move(entry));
                }
                changed = true;
            }

            std::stable_sort(working.gcodes.begin(), working.gcodes.end());
            plater->model().plates_custom_gcodes[idx] = working;

            if (changed) {
                if (preview_holds_plate_slider(*plater, idx)) {
                    GLCanvas3D* preview = plater->get_preview_canvas3D();
                    IMSlider*   slider  = preview->get_gcode_viewer().get_layers_slider();
                    slider->SetTicksValues(working);
                    preview->set_as_dirty();
                }
                plate->update_slice_result_valid_state(false);
                plater->set_plater_dirty(true);
            }

            out = json{
                {"plate_index", idx},
                {"plate", idx},
                {"layers", zs.size()},
                {"changed", changed},
                {"layer_gcode", serialize_layer_gcodes(working, zs)},
            };
            if (changed)
                out["note"] = "The plate's slice state was invalidated; re-slice before exporting G-code.";
            if (pause_added_without_gcode)
                out["warnings"] = json::array({"machine_pause_gcode is empty on the active printer preset."});
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(set_custom_gcode_cmd));

    Automation::NativeCommand calib_cmd;
    calib_cmd.key         = "calibration_generate_test";
    calib_cmd.title       = "Generate a calibration test project";
    calib_cmd.group       = "Plate";
    calib_cmd.description = "Generate any of the 9 Calibration menu test projects headlessly (temperature, max_volumetric, pressure_advance, flow_ratio, retraction, vfa, cornering/junction_deviation, input_shaping_freq, input_shaping_damp) with validated dialog defaults.";
    calib_cmd.listed      = true;
    calib_cmd.destructive = true;
    calib_cmd.guard       = Automation::CommandGuard::Mutate;
    calib_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"test"})},
        {"properties",
         {
             {"test",
              {{"type", "string"},
               {"enum", json::array({"temperature", "max_volumetric", "pressure_advance", "flow_ratio", "retraction", "vfa", "cornering",
                                     "junction_deviation", "input_shaping_freq", "input_shaping_damp"})}}},
             {"method",
              {{"type", "string"},
               {"enum", json::array({"tower", "line", "pattern", "pass1", "pass2", "yolo", "yolo_perfectionist"})},
               {"description", "Method for pressure_advance (tower|line|pattern, default tower) or flow_ratio (yolo|yolo_perfectionist|pass1|pass2, default yolo)."}}},
             {"filament_slot", {{"type", "integer"}, {"minimum", 1}, {"description", "1-based physical filament slot to target (not a mixed slot). Default 1."}}},
             {"start", {{"type", "number"}, {"description", "Start swept value (or damping for input_shaping_freq)."}}},
             {"end", {{"type", "number"}, {"description", "End swept value."}}},
             {"step", {{"type", "number"}, {"description", "Step value for max_volumetric, pressure_advance, retraction, vfa, temperature."}}},
             {"start_y", {{"type", "number"}, {"description", "Start Y frequency (Hz) for input_shaping_freq."}}},
             {"end_y", {{"type", "number"}, {"description", "End Y frequency (Hz) for input_shaping_freq."}}},
             {"damping", {{"type", "number"}, {"description", "Damping ratio for input_shaping_freq (default 0.15)."}}},
             {"freq_x", {{"type", "number"}, {"description", "X frequency (Hz) for input_shaping_damp (default 30)."}}},
             {"freq_y", {{"type", "number"}, {"description", "Y frequency (Hz) for input_shaping_damp (default freq_x)."}}},
             {"test_model",
              {{"type", "string"},
               {"enum", json::array({"ringing_tower", "fast_tower"})},
               {"description", "Model variant for input_shaping_* / cornering / junction_deviation."}}},
             {"print_numbers", {{"type", "boolean"}, {"description", "Print numbers beside PA line test (default true)."}}},
             {"accelerations", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}}}, {"description", "Optional acceleration list for PA pattern."}}},
             {"speeds", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}}}, {"description", "Optional speed list for PA pattern."}}},
             {"discard_changes", {{"type", "boolean"}, {"description", "Discard unsaved project changes before replacing the workspace. Default false."}}},
             {"preset_changes",
              {{"type", "string"},
               {"enum", json::array({"keep", "discard"})},
               {"description", "How to handle unsaved preset edits: 'keep' or 'discard' (default 'keep')."}}},
         }},
    };
    calib_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Main window plater is not available", {{"code", "no_plater"}});
            if (plater->printer_technology() != ptFFF)
                throw Automation::ToolFailure("Calibration tests require an FFF printer", {{"code", "unsupported_printer"}});

            const bool        discard_proj    = args.value("discard_changes", false);
            const std::string preset_changes  = args.value("preset_changes", std::string{"keep"});
            if (plater->is_project_dirty() && !discard_proj) {
                throw Automation::ToolFailure("Current project has unsaved changes; pass discard_changes=true to replace it",
                                              {{"code", "unsaved_changes"}});
            }

            PresetBundle& bundle    = *wxGetApp().preset_bundle;
            const size_t  mixed_cnt = bundle.mixed_filaments.enabled_count();
            const size_t  physical  = bundle.filament_presets.size() > mixed_cnt ? (bundle.filament_presets.size() - mixed_cnt) : bundle.filament_presets.size();
            const int     slot      = args.value("filament_slot", 1);
            if (slot < 1 || size_t(slot) > physical) {
                throw Automation::ToolFailure(
                    "filament_slot must be between 1 and " + std::to_string(std::max<size_t>(1, physical)) + " (physical slots only)",
                    {{"code", "invalid_filament_slot"}});
            }

            const std::string test = args.at("test").get<std::string>();
            Calib_Params      params;
            params.extruder_id = slot - 1;
            std::vector<std::string> warnings;
            std::string              flow_method = args.value("method", std::string{"yolo"});

            const auto parse_test_model = [&args]() -> int {
                const std::string m = args.value("test_model", std::string{"ringing_tower"});
                return m == "fast_tower" ? 1 : 0;
            };

            if (test == "temperature") {
                params.mode  = CalibMode::Calib_Temp_Tower;
                params.start = args.value("start", 230.0);
                params.end   = args.value("end", 190.0);
                params.step  = args.value("step", 5.0);
                if (params.end > params.start - 5.0 || params.end < 155.0 || params.start > 350.0)
                    throw Automation::ToolFailure("temperature requires 155 <= end <= start - 5 <= 350", {{"code", "invalid_arguments"}});
            } else if (test == "max_volumetric") {
                params.mode  = CalibMode::Calib_Vol_speed_Tower;
                params.start = args.value("start", 5.0);
                params.end   = args.value("end", 20.0);
                params.step  = args.value("step", 0.5);
                if (params.start <= 0.0 || params.step <= 0.0 || params.end < params.start + params.step)
                    throw Automation::ToolFailure("max_volumetric requires start > 0, step > 0, end >= start + step", {{"code", "invalid_arguments"}});
            } else if (test == "pressure_advance") {
                const std::string method = args.value("method", std::string{"tower"});
                if (method == "line") {
                    params.mode          = CalibMode::Calib_PA_Line;
                    params.start         = args.value("start", 0.0);
                    params.end           = args.value("end", 0.1);
                    params.step          = args.value("step", 0.002);
                    params.print_numbers = args.value("print_numbers", true);
                } else if (method == "pattern") {
                    params.mode          = CalibMode::Calib_PA_Pattern;
                    params.start         = args.value("start", 0.0);
                    params.end           = args.value("end", 0.08);
                    params.step          = args.value("step", 0.005);
                    params.print_numbers = args.value("print_numbers", true);
                    if (args.contains("accelerations")) {
                        for (const auto& v : args["accelerations"])
                            params.accelerations.push_back(v.get<double>());
                    }
                    if (args.contains("speeds")) {
                        for (const auto& v : args["speeds"])
                            params.speeds.push_back(v.get<double>());
                    }
                } else if (method == "tower") {
                    params.mode          = CalibMode::Calib_PA_Tower;
                    params.start         = args.value("start", 0.0);
                    params.end           = args.value("end", 0.1);
                    params.step          = args.value("step", 0.002);
                    params.print_numbers = false;
                } else {
                    throw Automation::ToolFailure("pressure_advance method must be 'tower', 'line', or 'pattern'", {{"code", "invalid_arguments"}});
                }
                if (params.start < 0.0 || params.step < 0.001 || params.end < params.start + params.step)
                    throw Automation::ToolFailure("pressure_advance requires start >= 0, step >= 0.001, end >= start + step", {{"code", "invalid_arguments"}});
            } else if (test == "flow_ratio") {
                params.mode = CalibMode::Calib_Flow_Rate;
                if (flow_method != "yolo" && flow_method != "yolo_perfectionist" && flow_method != "pass1" && flow_method != "pass2")
                    throw Automation::ToolFailure("flow_ratio method must be 'yolo', 'yolo_perfectionist', 'pass1', or 'pass2'", {{"code", "invalid_arguments"}});
            } else if (test == "retraction") {
                params.mode  = CalibMode::Calib_Retraction_tower;
                params.start = args.value("start", 0.0);
                params.end   = args.value("end", 2.0);
                params.step  = args.value("step", 0.1);
                if (params.start < 0.0 || params.step <= 0.0 || params.end < params.start + params.step)
                    throw Automation::ToolFailure("retraction requires start >= 0, step > 0, end >= start + step", {{"code", "invalid_arguments"}});
            } else if (test == "vfa") {
                params.mode  = CalibMode::Calib_VFA_Tower;
                params.start = args.value("start", 40.0);
                params.end   = args.value("end", 200.0);
                params.step  = args.value("step", 10.0);
                if (params.start <= 10.0 || params.step <= 0.0 || params.end < params.start + params.step)
                    throw Automation::ToolFailure("vfa requires start > 10, step > 0, end >= start + step", {{"code", "invalid_arguments"}});
            } else if (test == "cornering" || test == "junction_deviation") {
                params.mode       = CalibMode::Calib_Junction_Deviation;
                params.start      = args.value("start", 0.0);
                params.end        = args.value("end", 0.25);
                params.test_model = parse_test_model();
                if (params.start < 0.0 || params.end >= 1.0 || params.start >= params.end)
                    throw Automation::ToolFailure("junction_deviation requires 0 <= start < end < 1", {{"code", "invalid_arguments"}});
                if (params.end > 0.3)
                    warnings.push_back("High junction deviation (> 0.3) may cause layer shifts.");
            } else if (test == "input_shaping_freq") {
                params.mode       = CalibMode::Calib_Input_shaping_freq;
                params.freqStartX = args.value("start", 15.0);
                params.freqEndX   = args.value("end", 110.0);
                params.freqStartY = args.value("start_y", params.freqStartX);
                params.freqEndY   = args.value("end_y", params.freqEndX);
                params.start      = args.value("damping", 0.15);
                params.test_model = parse_test_model();
                if (params.freqStartX < 0.0 || params.freqEndX > 500.0 || params.freqStartX >= params.freqEndX ||
                    params.freqStartY < 0.0 || params.freqEndY > 500.0 || params.freqStartY >= params.freqEndY ||
                    params.start < 0.0 || params.start >= 1.0) {
                    throw Automation::ToolFailure("input_shaping_freq requires 0 <= start < end <= 500 Hz and 0 <= damping < 1", {{"code", "invalid_arguments"}});
                }
            } else if (test == "input_shaping_damp") {
                params.mode       = CalibMode::Calib_Input_shaping_damp;
                params.freqStartX = args.value("freq_x", 30.0);
                params.freqStartY = args.value("freq_y", params.freqStartX);
                params.start      = args.value("start", 0.0);
                params.end        = args.value("end", 0.40);
                params.test_model = parse_test_model();
                if (params.freqStartX < 0.0 || params.freqStartX > 500.0 || params.freqStartY < 0.0 || params.freqStartY > 500.0 ||
                    params.start < 0.0 || params.end > 1.0 || params.start >= params.end) {
                    throw Automation::ToolFailure("input_shaping_damp requires 0 <= freq <= 500 Hz and 0 <= start < end <= 1", {{"code", "invalid_arguments"}});
                }
            } else {
                throw Automation::ToolFailure("Unknown calibration test: " + test, {{"code", "invalid_arguments"}});
            }

            if (preset_changes == "discard" && wxGetApp().has_current_preset_changes()) {
                for (Preset::Type t : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER}) {
                    if (Tab* tab = wxGetApp().get_tab(t)) {
                        if (tab->current_preset_is_dirty())
                            tab->load_current_preset();
                    }
                }
            }

            // Clear project silently first so internal Plater::calib_*'s new_project(false, false, ...)
            // does not open an interactive save-changes modal dialog.
            plater->new_project(/*skip_confirm=*/true, /*silent=*/true);

            switch (params.mode) {
            case CalibMode::Calib_Temp_Tower: plater->calib_temp(params); break;
            case CalibMode::Calib_Vol_speed_Tower: plater->calib_max_vol_speed(params); break;
            case CalibMode::Calib_PA_Tower:
            case CalibMode::Calib_PA_Line:
            case CalibMode::Calib_PA_Pattern: plater->calib_pa(params); break;
            case CalibMode::Calib_Flow_Rate:
                plater->calib_flowrate(flow_method == "yolo" || flow_method == "yolo_perfectionist",
                                       (flow_method == "pass2" || flow_method == "yolo_perfectionist") ? 2 : 1);
                break;
            case CalibMode::Calib_Retraction_tower: plater->calib_retraction(params); break;
            case CalibMode::Calib_VFA_Tower: plater->calib_VFA(params); break;
            case CalibMode::Calib_Junction_Deviation: plater->calib_junction_deviation(params); break;
            case CalibMode::Calib_Input_shaping_freq: plater->calib_input_shaping_freq(params); break;
            case CalibMode::Calib_Input_shaping_damp: plater->calib_input_shaping_damp(params); break;
            default: break;
            }

            json used_params{
                {"filament_slot", slot},
                {"extruder_id", params.extruder_id},
            };
            if (params.mode == CalibMode::Calib_Flow_Rate) {
                used_params["method"] = flow_method;
            } else if (params.mode == CalibMode::Calib_Input_shaping_freq) {
                used_params["start"]      = params.freqStartX;
                used_params["end"]        = params.freqEndX;
                used_params["start_y"]    = params.freqStartY;
                used_params["end_y"]      = params.freqEndY;
                used_params["damping"]    = params.start;
                used_params["test_model"] = params.test_model == 1 ? "fast_tower" : "ringing_tower";
            } else if (params.mode == CalibMode::Calib_Input_shaping_damp) {
                used_params["freq_x"]     = params.freqStartX;
                used_params["freq_y"]     = params.freqStartY;
                used_params["start"]      = params.start;
                used_params["end"]        = params.end;
                used_params["test_model"] = params.test_model == 1 ? "fast_tower" : "ringing_tower";
            } else if (params.mode == CalibMode::Calib_Junction_Deviation) {
                used_params["start"]      = params.start;
                used_params["end"]        = params.end;
                used_params["test_model"] = params.test_model == 1 ? "fast_tower" : "ringing_tower";
            } else {
                used_params["start"] = params.start;
                used_params["end"]   = params.end;
                used_params["step"]  = params.step;
                if (params.mode == CalibMode::Calib_PA_Line || params.mode == CalibMode::Calib_PA_Pattern) {
                    used_params["method"]        = params.mode == CalibMode::Calib_PA_Line ? "line" : "pattern";
                    used_params["print_numbers"] = params.print_numbers;
                } else if (params.mode == CalibMode::Calib_PA_Tower) {
                    used_params["method"] = "tower";
                }
            }

            out = json{
                {"generated", true},
                {"test", test},
                {"project", std::string(plater->get_project_filename().ToUTF8().data())},
                {"object_count", plater->model().objects.size()},
                {"plate_count", plater->get_partplate_list().get_plate_count()},
                {"params", std::move(used_params)},
                {"result_keys", calib_result_keys_for(params.mode)},
                {"warnings", warnings},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(calib_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
