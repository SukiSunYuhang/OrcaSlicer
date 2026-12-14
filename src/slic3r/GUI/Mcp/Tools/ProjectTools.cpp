#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/ProjectOps.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json serialize_imported_objects(const std::vector<Ops::ImportedObjectInfo>& objs)
{
    json arr = json::array();
    for (const auto& obj : objs)
        arr.push_back(json{{"index", obj.index}, {"name", obj.name}});
    return arr;
}

std::string stringify_setting_value(const json& val)
{
    if (val.is_string())
        return val.get<std::string>();
    if (val.is_boolean())
        return val.get<bool>() ? "1" : "0";
    if (val.is_number_integer())
        return std::to_string(val.get<long long>());
    if (val.is_number_float())
        return std::to_string(val.get<double>());
    return val.dump();
}

} // namespace

void register_project_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand new_cmd;
    new_cmd.key         = "project_new";
    new_cmd.title       = "Create a new empty project";
    new_cmd.group       = "Project";
    new_cmd.description = "Clear the current workspace and start a new project. Refuses if the project has unsaved changes unless discard_changes=true.";
    new_cmd.listed      = true;
    new_cmd.destructive = true;
    new_cmd.guard       = Automation::CommandGuard::Mutate;
    new_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"discard_changes", {{"type", "boolean"}, {"description", "Discard unsaved changes without prompting. Default false."}}},
             {"name", {{"type", "string"}, {"description", "Optional initial project filename."}}},
         }},
    };
    new_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool        discard = args.value("discard_changes", false);
        const std::string name    = args.value("name", std::string{});
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::new_project(discard, name);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"created", true}, {"discarded_unsaved", res.value().discarded_unsaved}, {"project_name", res.value().project_name}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(new_cmd));

    Automation::NativeCommand open_cmd;
    open_cmd.key         = "project_open";
    open_cmd.title       = "Open a 3MF project file";
    open_cmd.group       = "Project";
    open_cmd.description = "Open an existing `.3mf` project from an absolute UTF-8 path. Refuses if the current project has unsaved changes unless discard_changes=true.";
    open_cmd.listed      = true;
    open_cmd.destructive = true;
    open_cmd.guard       = Automation::CommandGuard::Mutate;
    open_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute path to the .3mf project file."}}},
             {"discard_changes", {{"type", "boolean"}, {"description", "Discard current unsaved changes without prompting. Default false."}}},
         }},
    };
    open_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string path_str = args.at("path").get<std::string>();
        const bool        discard  = args.value("discard_changes", false);
        if (auto pre = Ops::validate_project_open_path(path_str); !pre)
            return refusal_to_result(pre.refusal());

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::open_project(path_str, discard);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"opened", true},
                {"path", res.value().path},
                {"object_count", res.value().object_count},
                {"plate_count", res.value().plate_count},
                {"objects", serialize_imported_objects(res.value().objects)},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(open_cmd));

    Automation::NativeCommand import_cmd;
    import_cmd.key         = "project_import";
    import_cmd.title       = "Import models or project files";
    import_cmd.group       = "Project";
    import_cmd.description = "Load one or more model files (STL, OBJ, 3MF, STEP, AMF, or ZIP archive of models) onto the current plate using absolute UTF-8 paths. "
                             "Reply: imported_count, object_count, objects (plus extracted_files when importing .zip archives).";
    import_cmd.listed      = true;
    import_cmd.guard       = Automation::CommandGuard::Mutate;
    import_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"paths"})},
        {"properties",
         {
             {"paths", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Absolute file paths to import."}}},
         }},
    };
    import_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const auto& arr = args.at("paths");
        if (!arr.is_array() || arr.empty())
            return Automation::ToolResult::error("'paths' must be a non-empty array of file paths", {{"code", "invalid_arguments"}});

        std::vector<std::string> files;
        files.reserve(arr.size());
        for (const auto& item : arr) {
            if (!item.is_string() || item.get<std::string>().empty())
                return Automation::ToolResult::error("Every element in 'paths' must be a non-empty string", {{"code", "invalid_arguments"}});
            files.push_back(item.get<std::string>());
        }

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::validate_and_import_models(files);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json objects = json::array();
            for (const auto& obj : res.value().objects)
                objects.push_back(json{{"index", obj.index}, {"name", obj.name}});
            out = json{
                {"imported_count", res.value().imported_count},
                {"object_count", res.value().object_count},
                {"objects", std::move(objects)},
            };
            if (!res.value().extracted_files.empty())
                out["extracted_files"] = res.value().extracted_files;
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(import_cmd));

    Automation::NativeCommand save_cmd;
    save_cmd.key         = "project_save";
    save_cmd.title       = "Save project as 3MF";
    save_cmd.group       = "Project";
    save_cmd.description = "Write a copy of the current project to an absolute `.3mf` file path. Requires parent directory to exist.";
    save_cmd.listed      = true;
    save_cmd.idempotent  = true;
    save_cmd.guard       = Automation::CommandGuard::Mutate;
    save_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute output path ending in .3mf."}}},
         }},
    };
    save_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string path_str = args.at("path").get<std::string>();
        if (auto pre = Ops::validate_3mf_export_path(path_str, /*require_parent_dir=*/true); !pre)
            return refusal_to_result(pre.refusal());

        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::export_3mf_copy(path_str, /*require_parent_dir=*/true);
            if (!res)
                throw refusal_to_failure(res.refusal());
        });

        return Automation::ToolResult::ok({{"path", path_str}, {"saved", true}});
    };
    catalog.add(std::move(save_cmd));

    Automation::NativeCommand export_gcode_cmd;
    export_gcode_cmd.key         = "project_export_gcode";
    export_gcode_cmd.title       = "Export sliced G-code";
    export_gcode_cmd.group       = "Project";
    export_gcode_cmd.description = "Copy the already-sliced G-code of the active (or specified) plate to an absolute `.gcode` path without opening a dialog. "
                                   "Run `plate_slice` first if the plate is not sliced yet.";
    export_gcode_cmd.listed      = true;
    export_gcode_cmd.idempotent  = true;
    export_gcode_cmd.guard       = Automation::CommandGuard::Mutate;
    export_gcode_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute output path for the exported G-code file."}}},
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based plate index. Default: active plate."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite destination if it already exists. Default false."}}},
         }},
    };
    export_gcode_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string        path_str  = args.at("path").get<std::string>();
        const bool               overwrite = args.value("overwrite", false);
        const std::optional<int> req_plate =
            args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;

        std::string src_gcode;
        int         used_plate = -1;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto prep = Ops::prepare_plate_gcode_source(path_str, req_plate, overwrite, src_gcode);
            if (!prep)
                throw refusal_to_failure(prep.refusal());
            used_plate = prep.value().plate_index;
        });

        auto copied = Ops::copy_plate_gcode(src_gcode, path_str, used_plate, overwrite);
        if (!copied)
            return refusal_to_result(copied.refusal());

        return Automation::ToolResult::ok({{"path", copied.value().path}, {"plate_index", copied.value().plate_index}, {"bytes", copied.value().bytes}});
    };
    catalog.add(std::move(export_gcode_cmd));

    Automation::NativeCommand export_cmd;
    export_cmd.key         = "project_export";
    export_cmd.title       = "Export project, sliced 3MF, STL, toolpaths OBJ, or G-code";
    export_cmd.group       = "Project";
    export_cmd.description = "Unified export helper supporting format='3mf', 'sliced_3mf', 'gcode_3mf', 'stl', 'toolpaths_obj', or 'gcode' (with all_plates / per_object / objects) to an absolute UTF-8 path.";
    export_cmd.listed      = true;
    export_cmd.idempotent  = true;
    export_cmd.guard       = Automation::CommandGuard::Mutate;
    export_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"format", "path"})},
        {"properties",
         {
             {"format",
              {{"type", "string"},
               {"enum", json::array({"3mf", "sliced_3mf", "gcode_3mf", "stl", "toolpaths_obj", "gcode"})},
               {"description", "Output format: 3mf, sliced_3mf (or gcode_3mf), stl, toolpaths_obj, or gcode."}}},
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute output file path (or directory for per_object STL export)."}}},
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate index for sliced_3mf, stl, toolpaths_obj, or gcode export."}}},
             {"all_plates", {{"type", "boolean"}, {"description", "For sliced_3mf / gcode_3mf export, package all sliced plates into a single .gcode.3mf (PLATE_ALL_IDX). Default false."}}},
             {"selection_only", {{"type", "boolean"}, {"description", "For stl export, export only currently selected objects. Default false."}}},
             {"objects", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"description", "For stl export, specific 0-based object indices."}}},
             {"per_object", {{"type", "boolean"}, {"description", "For stl export, write one .stl file per object. Default false."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite existing file(s) when true. Default false."}}},
         }},
    };
    export_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string        format         = args.at("format").get<std::string>();
        const std::string        path_str       = args.at("path").get<std::string>();
        const bool               all_plates     = args.value("all_plates", false);
        const bool               selection_only = args.value("selection_only", false);
        const bool               per_object     = args.value("per_object", false);
        const bool               overwrite      = args.value("overwrite", false);
        const std::optional<int> req_plate =
            args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        std::vector<std::size_t> objects;
        if (args.contains("objects") && args["objects"].is_array()) {
            for (const auto& item : args["objects"])
                objects.push_back(item.get<std::size_t>());
        }

        if (auto pre = Ops::validate_project_export_args(format, path_str, overwrite); !pre)
            return refusal_to_result(pre.refusal());

        if (format == "3mf") {
            ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
                auto res = Ops::export_3mf_copy(path_str, /*require_parent_dir=*/true);
                if (!res)
                    throw refusal_to_failure(res.refusal());
            });
            boost::system::error_code ec;
#ifdef _WIN32
            const boost::filesystem::path out_p(boost::nowide::widen(path_str));
#else
            const boost::filesystem::path out_p(path_str);
#endif
            const std::uintmax_t bytes = boost::filesystem::file_size(out_p, ec);
            return Automation::ToolResult::ok({{"format", "3mf"}, {"path", path_str}, {"bytes", static_cast<std::uint64_t>(bytes)}});
        }

        if (format == "sliced_3mf" || format == "gcode_3mf") {
            json out;
            ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
                auto res = Ops::export_sliced_3mf_file(path_str, req_plate, all_plates, overwrite);
                if (!res)
                    throw refusal_to_failure(res.refusal());
                out = json{
                    {"format", format},
                    {"path", res.value().path},
                    {"plate_index", res.value().plate_index},
                    {"all_plates", res.value().all_plates},
                    {"bytes", res.value().bytes},
                };
            });
            return Automation::ToolResult::ok(std::move(out));
        }

        if (format == "toolpaths_obj") {
            json out;
            ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
                auto res = Ops::export_toolpaths_obj_file(path_str, req_plate, overwrite);
                if (!res)
                    throw refusal_to_failure(res.refusal());
                out = json{
                    {"format", "toolpaths_obj"},
                    {"path", res.value().path},
                    {"plate_index", res.value().plate_index},
                    {"bytes", res.value().bytes},
                };
            });
            return Automation::ToolResult::ok(std::move(out));
        }

        if (format == "stl") {
            json out;
            ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
                auto res = Ops::export_stl_file(path_str, req_plate, selection_only, overwrite, objects, per_object);
                if (!res)
                    throw refusal_to_failure(res.refusal());
                out = json{{"format", "stl"}, {"path", res.value().path}, {"plate_index", res.value().plate_index}, {"bytes", res.value().bytes}};
                if (!res.value().files.empty()) {
                    json files = json::array();
                    for (const auto& f : res.value().files) {
                        files.push_back(json{
                            {"object_index", f.object_index},
                            {"name", f.name},
                            {"path", f.path},
                            {"bytes", f.bytes},
                        });
                    }
                    out["files"] = std::move(files);
                }
            });
            return Automation::ToolResult::ok(std::move(out));
        }

        std::string src_gcode;
        int         used_plate = -1;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto prep = Ops::prepare_plate_gcode_source(path_str, req_plate, overwrite, src_gcode);
            if (!prep)
                throw refusal_to_failure(prep.refusal());
            used_plate = prep.value().plate_index;
        });
        auto copied = Ops::copy_plate_gcode(src_gcode, path_str, used_plate, overwrite);
        if (!copied)
            return refusal_to_result(copied.refusal());
        return Automation::ToolResult::ok(
            {{"format", "gcode"}, {"path", copied.value().path}, {"plate_index", copied.value().plate_index}, {"bytes", copied.value().bytes}});
    };
    catalog.add(std::move(export_cmd));

    Automation::NativeCommand get_proj_settings;
    get_proj_settings.key         = "project_get_settings";
    get_proj_settings.title       = "Read project-level configuration";
    get_proj_settings.group       = "Project";
    get_proj_settings.description = "Read project-level configuration keys from PresetBundle::project_config (e.g. curr_bed_type, flush_multiplier).";
    get_proj_settings.listed      = true;
    get_proj_settings.read_only   = true;
    get_proj_settings.idempotent  = true;
    get_proj_settings.guard       = Automation::CommandGuard::Inspect;
    get_proj_settings.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Optional list of project config keys. Omit to return all keys."}}},
         }},
    };
    get_proj_settings.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        std::vector<std::string> keys;
        if (args.contains("keys") && args["keys"].is_array()) {
            for (const auto& k : args["keys"]) {
                if (k.is_string() && !k.get<std::string>().empty())
                    keys.push_back(k.get<std::string>());
            }
        }
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::get_project_settings(keys);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json values = json::object();
            for (const auto& [k, v] : res.value().values)
                values[k] = v;
            out = json{{"values", std::move(values)}, {"missing", res.value().missing}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(get_proj_settings));

    Automation::NativeCommand set_proj_settings;
    set_proj_settings.key         = "project_set_settings";
    set_proj_settings.title       = "Update project-level configuration";
    set_proj_settings.group       = "Project";
    set_proj_settings.description = "Update one or more keys in PresetBundle::project_config (e.g. curr_bed_type, flush_multiplier, prime_volume_mode).";
    set_proj_settings.listed      = true;
    set_proj_settings.guard       = Automation::CommandGuard::Mutate;
    set_proj_settings.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"values"})},
        {"properties",
         {
             {"values",
              {{"type", "object"},
               {"description", "Object mapping project config keys to string/number/boolean values."},
               {"additionalProperties", true}}},
         }},
    };
    set_proj_settings.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const auto& values_obj = args.at("values");
        if (!values_obj.is_object() || values_obj.empty())
            return Automation::ToolResult::error("'values' must be a non-empty object", {{"code", "invalid_arguments"}});
        std::vector<std::pair<std::string, std::string>> pairs;
        for (const auto& [k, v] : values_obj.items())
            pairs.emplace_back(k, stringify_setting_value(v));

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_project_settings(pairs);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json values = json::object();
            for (const auto& [k, v] : res.value().values)
                values[k] = v;
            out = json{{"applied", res.value().applied}, {"values", std::move(values)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(set_proj_settings));
}

}}} // namespace Slic3r::GUI::Mcp
