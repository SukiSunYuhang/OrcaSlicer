#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/PresetOps.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

Preset::Type parse_category_or_throw(const std::string& cat)
{
    auto res = Ops::parse_preset_category(cat);
    if (!res)
        throw refusal_to_failure(res.refusal());
    return res.value();
}

json serialize_preset_list(const Ops::PresetListResult& list)
{
    json items = json::array();
    for (const Ops::PresetEntry& p : list.presets) {
        items.push_back(json{
            {"name", p.name},
            {"is_system", p.is_system},
            {"is_user", p.is_user},
            {"is_compatible", p.is_compatible},
            {"is_visible", p.is_visible},
        });
    }
    return json{
        {"category", Ops::preset_category_name(list.type)},
        {"selected", list.selected},
        {"edited", list.edited},
        {"dirty", list.dirty},
        {"presets", std::move(items)},
    };
}

} // namespace

void register_preset_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "preset_list";
    list_cmd.title       = "List presets";
    list_cmd.group       = "Preset";
    list_cmd.description = "List available process, filament, and/or printer presets along with the currently selected and edited preset.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Inspect;
    list_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"category",
              {{"type", "string"},
               {"enum", json::array({"all", "process", "filament", "printer"})},
               {"description", "Preset category filter. Default 'all'."}}},
             {"include_hidden", {{"type", "boolean"}, {"description", "Include invisible presets. Default false."}}},
         }},
    };
    list_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string cat            = args.value("category", std::string("all"));
        const bool        include_hidden = args.value("include_hidden", false);

        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            if (cat == "all") {
                for (Preset::Type t : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER}) {
                    auto res = Ops::list_presets(t, include_hidden);
                    if (!res)
                        throw refusal_to_failure(res.refusal());
                    out[Ops::preset_category_name(t)] = serialize_preset_list(res.value());
                }
            } else {
                auto res = Ops::list_presets(parse_category_or_throw(cat), include_hidden);
                if (!res)
                    throw refusal_to_failure(res.refusal());
                out = serialize_preset_list(res.value());
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand select_cmd;
    select_cmd.key         = "preset_select";
    select_cmd.title       = "Select active preset";
    select_cmd.group       = "Preset";
    select_cmd.description = "Select the active process, printer, or filament-slot preset by display label or internal name.";
    select_cmd.listed      = true;
    select_cmd.guard       = Automation::CommandGuard::Mutate;
    select_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category", "name"})},
        {"properties",
         {
             {"category",
              {{"type", "string"},
               {"enum", json::array({"process", "filament", "printer"})},
               {"description", "Preset category: process, filament, or printer."}}},
             {"name", {{"type", "string"}, {"minLength", 1}, {"description", "Preset display label or internal name."}}},
             {"filament_slot",
              {{"type", "integer"}, {"minimum", 1}, {"description", "1-based filament slot when category='filament'. Default 1."}}},
         }},
    };
    select_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type type = parse_category_or_throw(args.at("category").get<std::string>());
        const std::string  name = args.at("name").get<std::string>();
        const int          slot = args.value("filament_slot", 1);

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            if (type == Preset::TYPE_FILAMENT) {
                auto bound = Ops::bind_filament_slot(slot, name);
                if (!bound)
                    throw refusal_to_failure(bound.refusal());
                out = json{
                    {"category", "filament"},
                    {"name", bound.value().target_name},
                    {"filament_slot", bound.value().slot_number},
                    {"selection_changed", bound.value().selection_changed},
                    {"slot_assignment_changed", bound.value().slot_assignment_changed},
                };
            } else {
                auto sel = Ops::select_preset(type, name);
                if (!sel)
                    throw refusal_to_failure(sel.refusal());
                out = json{
                    {"category", Ops::preset_category_name(sel.value().type)},
                    {"name", sel.value().target_name},
                    {"selection_changed", sel.value().selection_changed},
                };
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(select_cmd));

    Automation::NativeCommand get_cmd;
    get_cmd.key         = "settings_get";
    get_cmd.title       = "Read preset setting values";
    get_cmd.group       = "Preset";
    get_cmd.description = "Read serialized configuration values for the given option keys in the currently edited process, filament, or printer preset.";
    get_cmd.listed      = true;
    get_cmd.read_only   = true;
    get_cmd.idempotent  = true;
    get_cmd.guard       = Automation::CommandGuard::Inspect;
    get_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category", "keys"})},
        {"properties",
         {
             {"category",
              {{"type", "string"},
               {"enum", json::array({"process", "filament", "printer"})},
               {"description", "Preset category: process, filament, or printer."}}},
             {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "List of option keys to read."}}},
             {"object_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based object index to read per-object overrides."}}},
         }},
    };
    get_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type type = parse_category_or_throw(args.at("category").get<std::string>());
        const auto&        arr  = args.at("keys");
        if (!arr.is_array() || arr.empty())
            return Automation::ToolResult::error("'keys' must be a non-empty array of option names", {{"code", "invalid_arguments"}});

        std::vector<std::string> keys;
        keys.reserve(arr.size());
        for (const auto& item : arr) {
            if (!item.is_string() || item.get<std::string>().empty())
                return Automation::ToolResult::error("Every key in 'keys' must be a non-empty string", {{"code", "invalid_arguments"}});
            keys.push_back(item.get<std::string>());
        }
        const std::optional<std::size_t> obj_idx =
            args.contains("object_index") ? std::optional<std::size_t>(args["object_index"].get<std::size_t>()) : std::nullopt;

        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = obj_idx.has_value() ? Ops::read_object_settings(*obj_idx, keys) : Ops::read_preset_settings(type, keys);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json values = json::object();
            for (const auto& kv : res.value().values)
                values[kv.first] = kv.second;
            json missing = json::array();
            for (const auto& k : res.value().missing)
                missing.push_back(k);

            out = json{
                {"category", Ops::preset_category_name(res.value().type)},
                {"preset", res.value().preset_name},
                {"dirty", res.value().dirty},
                {"values", std::move(values)},
                {"missing", std::move(missing)},
            };
            if (obj_idx.has_value())
                out["object_index"] = *obj_idx;
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(get_cmd));

    Automation::NativeCommand set_cmd;
    set_cmd.key         = "settings_set";
    set_cmd.title       = "Modify preset settings";
    set_cmd.group       = "Preset";
    set_cmd.description = "Apply configuration option overrides to the active process, filament, or printer preset, or to a specific object (object_index).";
    set_cmd.listed      = true;
    set_cmd.guard       = Automation::CommandGuard::Mutate;
    set_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category", "values"})},
        {"properties",
         {
             {"category",
              {{"type", "string"},
               {"enum", json::array({"process", "filament", "printer"})},
               {"description", "Preset category: process, filament, or printer."}}},
             {"values",
              {{"type", "object"},
               {"additionalProperties", true},
               {"description", "Object mapping option keys to string, number, or boolean values."}}},
             {"object_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based object index to apply per-object overrides."}}},
         }},
    };
    set_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type type = parse_category_or_throw(args.at("category").get<std::string>());
        const auto&        obj  = args.at("values");
        if (!obj.is_object() || obj.empty())
            return Automation::ToolResult::error("'values' must be a non-empty JSON object", {{"code", "invalid_arguments"}});

        std::vector<std::pair<std::string, std::string>> staged;
        staged.reserve(obj.size());
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            if (it.key().empty())
                return Automation::ToolResult::error("Setting key cannot be empty", {{"code", "invalid_arguments"}});
            std::string serialized;
            if (it.value().is_string())
                serialized = it.value().get<std::string>();
            else if (it.value().is_boolean())
                serialized = it.value().get<bool>() ? "1" : "0";
            else if (it.value().is_number())
                serialized = it.value().dump();
            else
                return Automation::ToolResult::error("Setting value for '" + it.key() + "' must be a string, number, or boolean",
                                                     {{"code", "invalid_arguments"}});
            staged.emplace_back(it.key(), std::move(serialized));
        }
        const std::optional<std::size_t> obj_idx =
            args.contains("object_index") ? std::optional<std::size_t>(args["object_index"].get<std::size_t>()) : std::nullopt;

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = obj_idx.has_value() ? Ops::apply_object_settings(*obj_idx, staged) : Ops::apply_preset_settings(type, staged);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"category", Ops::preset_category_name(res.value().type)},
                {"preset", res.value().target_name},
                {"applied_keys", res.value().applied_keys},
                {"dirty", res.value().dirty},
            };
            if (obj_idx.has_value())
                out["object_index"] = *obj_idx;
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(set_cmd));

    Automation::NativeCommand save_cmd;
    save_cmd.key         = "preset_save";
    save_cmd.title       = "Save preset";
    save_cmd.group       = "Preset";
    save_cmd.description = "Save the currently edited process, filament, or printer preset under a user preset name (or into the project).";
    save_cmd.listed      = true;
    save_cmd.guard       = Automation::CommandGuard::Mutate;
    save_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category", "name"})},
        {"properties",
         {
             {"category", {{"type", "string"}, {"enum", json::array({"process", "filament", "printer"})}, {"description", "Preset category."}}},
             {"name", {{"type", "string"}, {"minLength", 1}, {"description", "User preset name to save as."}}},
             {"detach", {{"type", "boolean"}, {"description", "Save as a detached user preset. Default false."}}},
             {"save_to_project", {{"type", "boolean"}, {"description", "Save inside the 3MF project. Default false."}}},
         }},
    };
    save_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type type            = parse_category_or_throw(args.at("category").get<std::string>());
        const std::string  name            = args.at("name").get<std::string>();
        const bool         detach          = args.value("detach", false);
        const bool         save_to_project = args.value("save_to_project", false);
        json               out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::save_preset(type, name, detach, save_to_project);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"saved", true},
                {"category", Ops::preset_category_name(res.value().type)},
                {"name", res.value().name},
                {"save_to_project", res.value().saved_to_project},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(save_cmd));

    Automation::NativeCommand del_cmd;
    del_cmd.key         = "preset_delete";
    del_cmd.title       = "Delete user preset";
    del_cmd.group       = "Preset";
    del_cmd.description = "Delete a user preset by category and name. System presets are protected and refused.";
    del_cmd.listed      = true;
    del_cmd.destructive = true;
    del_cmd.guard       = Automation::CommandGuard::Mutate;
    del_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category", "name"})},
        {"properties",
         {
             {"category", {{"type", "string"}, {"enum", json::array({"process", "filament", "printer"})}, {"description", "Preset category."}}},
             {"name", {{"type", "string"}, {"minLength", 1}, {"description", "User preset name to delete."}}},
         }},
    };
    del_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type type = parse_category_or_throw(args.at("category").get<std::string>());
        const std::string  name = args.at("name").get<std::string>();
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::delete_preset(type, name);
            if (!res)
                throw refusal_to_failure(res.refusal());
        });
        return Automation::ToolResult::ok({{"deleted", true}, {"category", Ops::preset_category_name(type)}, {"name", name}});
    };
    catalog.add(std::move(del_cmd));

    Automation::NativeCommand list_settings_cmd;
    list_settings_cmd.key         = "settings_list";
    list_settings_cmd.title       = "Search and list preset setting keys";
    list_settings_cmd.group       = "Preset";
    list_settings_cmd.description = "Search configuration keys across active presets by substring (key, label, tooltip), optionally filtering to modified-only settings.";
    list_settings_cmd.listed      = true;
    list_settings_cmd.read_only   = true;
    list_settings_cmd.idempotent  = true;
    list_settings_cmd.guard       = Automation::CommandGuard::Inspect;
    list_settings_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"category", {{"type", "string"}, {"enum", json::array({"all", "process", "filament", "printer"})}, {"description", "Preset category filter. Default 'all'."}}},
             {"query", {{"type", "string"}, {"description", "Case-insensitive substring matched against option key, label, or tooltip."}}},
             {"modified_only", {{"type", "boolean"}, {"description", "Only return options modified from the selected base preset. Default false."}}},
             {"include_meta", {{"type", "boolean"}, {"description", "Include label, tooltip, and enum_values metadata. Default false."}}},
             {"offset", {{"type", "integer"}, {"minimum", 0}, {"description", "Pagination offset. Default 0."}}},
             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 200}, {"description", "Maximum entries returned. Default 50."}}},
         }},
    };
    list_settings_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string category      = args.value("category", std::string{"all"});
        const std::string query         = args.value("query", std::string{});
        const bool        modified_only = args.value("modified_only", false);
        const bool        include_meta  = args.value("include_meta", false);
        const std::size_t offset        = args.value("offset", std::size_t{0});
        const std::size_t limit         = args.value("limit", std::size_t{50});

        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::search_preset_settings(category, query, modified_only, include_meta, offset, limit);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json items = json::array();
            for (const Ops::SettingMetaItem& s : res.value().items) {
                json entry{
                    {"key", s.key},
                    {"category", s.category},
                    {"value", s.value},
                    {"modified", s.modified},
                };
                if (include_meta) {
                    if (!s.label.empty())
                        entry["label"] = s.label;
                    if (!s.tooltip.empty())
                        entry["tooltip"] = s.tooltip;
                    if (!s.enum_values.empty())
                        entry["enum_values"] = s.enum_values;
                }
                items.push_back(std::move(entry));
            }
            out = json{{"total", res.value().total}, {"offset", offset}, {"limit", limit}, {"items", std::move(items)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(list_settings_cmd));

    Automation::NativeCommand reset_cmd;
    reset_cmd.key         = "settings_reset";
    reset_cmd.title       = "Reset modified preset settings";
    reset_cmd.group       = "Preset";
    reset_cmd.description = "Reset specified option keys (or all modified keys with reset_all=true) back to the selected base preset values.";
    reset_cmd.listed      = true;
    reset_cmd.guard       = Automation::CommandGuard::Mutate;
    reset_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category"})},
        {"properties",
         {
             {"category", {{"type", "string"}, {"enum", json::array({"process", "filament", "printer"})}, {"description", "Preset category."}}},
             {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Option keys to revert."}}},
             {"reset_all", {{"type", "boolean"}, {"description", "Revert all modified options in the category. Default false."}}},
         }},
    };
    reset_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type       type      = parse_category_or_throw(args.at("category").get<std::string>());
        const bool               reset_all = args.value("reset_all", false);
        std::vector<std::string> keys;
        if (args.contains("keys") && args["keys"].is_array()) {
            for (const auto& k : args["keys"]) {
                if (k.is_string() && !k.get<std::string>().empty())
                    keys.push_back(k.get<std::string>());
            }
        }
        if (!reset_all && keys.empty())
            return Automation::ToolResult::error("Provide 'keys' or set reset_all=true", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::reset_preset_settings(type, keys, reset_all);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"category", Ops::preset_category_name(res.value().type)},
                {"preset", res.value().target_name},
                {"reverted_keys", res.value().applied_keys},
                {"dirty", res.value().dirty},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(reset_cmd));

    Automation::NativeCommand import_cmd;
    import_cmd.key         = "preset_import";
    import_cmd.title       = "Import preset files";
    import_cmd.group       = "Preset";
    import_cmd.description = "Headlessly import presets from .json, .zip, .orca_printer, or .orca_filament file paths.";
    import_cmd.listed      = true;
    import_cmd.guard       = Automation::CommandGuard::Mutate;
    import_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Single preset file path."}}},
             {"paths", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Array of preset file paths."}}},
             {"on_conflict",
              {{"type", "string"}, {"enum", json::array({"skip", "overwrite"})}, {"description", "Conflict handling policy. Default 'skip'."}}},
         }},
    };
    import_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        std::vector<std::string> files;
        if (args.contains("path") && args["path"].is_string() && !args["path"].get<std::string>().empty())
            files.push_back(args["path"].get<std::string>());
        if (args.contains("paths") && args["paths"].is_array()) {
            for (const auto& p : args["paths"]) {
                if (p.is_string() && !p.get<std::string>().empty())
                    files.push_back(p.get<std::string>());
            }
        }
        if (files.empty())
            return Automation::ToolResult::error("Provide 'path' or non-empty 'paths'", {{"code", "invalid_arguments"}});
        const bool overwrite = args.value("on_conflict", std::string{"skip"}) == "overwrite";

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::import_presets_from_files(files, overwrite);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"imported", true},
                {"files", res.value().imported_files},
                {"substitutions", res.value().substitutions},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(import_cmd));

    Automation::NativeCommand export_cmd;
    export_cmd.key         = "preset_export";
    export_cmd.title       = "Export presets to folder";
    export_cmd.group       = "Preset";
    export_cmd.description = "Headlessly export user/modified presets into a destination folder without opening interactive dialogs.";
    export_cmd.listed      = true;
    export_cmd.guard       = Automation::CommandGuard::Mutate;
    export_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Existing destination directory path."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite existing exported preset files. Default false."}}},
             {"include_modified", {{"type", "boolean"}, {"description", "Include modified preset overrides. Default true."}}},
             {"export_system", {{"type", "boolean"}, {"description", "Include system base settings. Default false."}}},
         }},
    };
    export_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string folder           = args.at("path").get<std::string>();
        const bool        overwrite        = args.value("overwrite", false);
        const bool        include_modified = args.value("include_modified", true);
        const bool        export_system    = args.value("export_system", false);

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::export_presets_to_folder(folder, overwrite, include_modified, export_system);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"exported", true},
                {"count", res.value().exported_files.size()},
                {"files", res.value().exported_files},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(export_cmd));

    Automation::NativeCommand pages_cmd;
    pages_cmd.key         = "settings_list_pages";
    pages_cmd.title       = "List settings pages and option groups";
    pages_cmd.group       = "Preset";
    pages_cmd.description = "List all UI pages and option groups (plus their setting keys) for the process, filament, or printer preset tab.";
    pages_cmd.listed      = true;
    pages_cmd.read_only   = true;
    pages_cmd.idempotent  = true;
    pages_cmd.guard       = Automation::CommandGuard::Inspect;
    pages_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"category"})},
        {"properties",
         {
             {"category",
              {{"type", "string"},
               {"enum", json::array({"process", "filament", "printer"})},
               {"description", "Preset tab category: process, filament, or printer."}}},
         }},
    };
    pages_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const Preset::Type type = parse_category_or_throw(args.at("category").get<std::string>());
        json               out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_settings_pages(type);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json pages = json::array();
            for (const auto& p : res.value().pages) {
                json groups = json::array();
                for (const auto& g : p.groups) {
                    groups.push_back(json{
                        {"title", g.title},
                        {"option_count", g.option_count},
                        {"keys", g.keys},
                    });
                }
                pages.push_back(json{
                    {"title", p.title},
                    {"groups", std::move(groups)},
                });
            }
            out = json{
                {"category", Ops::preset_category_name(res.value().type)},
                {"page_count", pages.size()},
                {"pages", std::move(pages)},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(pages_cmd));

    Automation::NativeCommand mode_cmd;
    mode_cmd.key         = "settings_set_mode";
    mode_cmd.title       = "Set settings visibility mode";
    mode_cmd.group       = "Preset";
    mode_cmd.description = "Switch Snapmaker Orca settings visibility mode between simple, advanced, and develop (developer).";
    mode_cmd.listed      = true;
    mode_cmd.idempotent  = true;
    mode_cmd.guard       = Automation::CommandGuard::Mutate;
    mode_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"mode"})},
        {"properties",
         {
             {"mode",
              {{"type", "string"},
               {"enum", json::array({"simple", "advanced", "develop", "developer"})},
               {"description", "Target visibility mode."}}},
         }},
    };
    mode_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string mode = args.at("mode").get<std::string>();
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_settings_mode(mode);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"previous_mode", res.value().previous_mode},
                {"mode", res.value().mode},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(mode_cmd));

    Automation::NativeCommand vendors_cmd;
    vendors_cmd.key         = "preset_list_vendors";
    vendors_cmd.title       = "List available printer vendors and models";
    vendors_cmd.group       = "Preset";
    vendors_cmd.description = "Enumerate loaded vendor profiles, printer models, and available/installed nozzle variants from PresetBundle::vendors.";
    vendors_cmd.listed      = true;
    vendors_cmd.read_only   = true;
    vendors_cmd.idempotent  = true;
    vendors_cmd.guard       = Automation::CommandGuard::Inspect;
    vendors_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"query", {{"type", "string"}, {"description", "Optional case-insensitive substring matched against vendor or model name/id."}}},
             {"installed_only", {{"type", "boolean"}, {"description", "Only return models with at least one enabled variant. Default false."}}},
         }},
    };
    vendors_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string query          = args.value("query", std::string{});
        const bool        installed_only = args.value("installed_only", false);
        json              out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_vendor_profiles(query, installed_only);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json vendors = json::array();
            for (const auto& v : res.value()) {
                json models = json::array();
                for (const auto& m : v.models) {
                    models.push_back(json{
                        {"id", m.id},
                        {"name", m.name},
                        {"technology", m.technology},
                        {"variants", m.variants},
                        {"installed_variants", m.installed_variants},
                    });
                }
                vendors.push_back(json{
                    {"id", v.id},
                    {"name", v.name},
                    {"models", std::move(models)},
                });
            }
            out = json{{"vendor_count", vendors.size()}, {"vendors", std::move(vendors)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(vendors_cmd));

    Automation::NativeCommand install_cmd;
    install_cmd.key         = "preset_install_bundle";
    install_cmd.title       = "Enable/install a vendor printer model bundle";
    install_cmd.group       = "Preset";
    install_cmd.description = "Enable a printer vendor model and its nozzle variants in AppConfig and refresh PresetBundle installed printers.";
    install_cmd.listed      = true;
    install_cmd.guard       = Automation::CommandGuard::Mutate;
    install_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"vendor", "model"})},
        {"properties",
         {
             {"vendor", {{"type", "string"}, {"minLength", 1}, {"description", "Vendor id or display name (from preset_list_vendors)."}}},
             {"model", {{"type", "string"}, {"minLength", 1}, {"description", "Printer model id or display name."}}},
             {"variants", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Optional nozzle variant list (default all offered variants)."}}},
         }},
    };
    install_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string vendor = args.at("vendor").get<std::string>();
        const std::string model  = args.at("model").get<std::string>();
        std::vector<std::string> variants;
        if (args.contains("variants") && args["variants"].is_array()) {
            for (const auto& v : args["variants"]) {
                if (v.is_string() && !v.get<std::string>().empty())
                    variants.push_back(v.get<std::string>());
            }
        }
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::install_vendor_bundle(vendor, model, variants);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"installed", true},
                {"id", res.value().id},
                {"name", res.value().name},
                {"technology", res.value().technology},
                {"variants", res.value().variants},
                {"installed_variants", res.value().installed_variants},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(install_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
