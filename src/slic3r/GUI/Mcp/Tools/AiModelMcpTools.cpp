#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/ai_assistant/AIModelTools.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/AIModelTools.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Operations/AiPreviewOps.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <utility>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json run_model_op(Automation::ToolContext& ctx,
                  const std::string&       operation,
                  const std::string&       object_id,
                  const std::string&       volume_id,
                  const json&              parameters,
                  bool                     preview,
                  const std::string&       snapshot_name)
{
    json out;
    ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
        try {
            AIPrintAssistant::ModelOperation op{ai_model_context(*plater, false).id, operation, object_id, volume_id, parameters};
            auto                             edit = ai_prepare_model_edit(*plater, op);
            out                                   = edit.result;
            if (!object_id.empty() && !out.contains("object_id"))
                out["object_id"] = object_id;
            if (preview) {
                plater->ai_preview_session().begin_or_continue(*plater);
                {
                    Plater::SuppressSnapshots suppress(plater);
                    ai_commit_model_edit(*plater, std::move(edit), "Preview " + snapshot_name);
                }
                plater->ai_preview_session().record_step(*plater);
                out["preview_steps"] = plater->ai_preview_session().steps();
            } else {
                ai_commit_model_edit(*plater, std::move(edit), snapshot_name);
            }
        } catch (const Automation::ToolFailure&) {
            throw;
        } catch (const std::exception& ex) {
            throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
        }
    });
    return out;
}

json run_native_handoff(Automation::ToolContext& ctx,
                        const std::string&       operation,
                        const std::string&       object_id,
                        const json&              parameters)
{
    json out;
    ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
        auto& session = plater->ai_preview_session();
        if (session.pending() && session.steps() > 0)
            throw Automation::ToolFailure("Apply or Dismiss the live preview before using a native workspace tool.",
                                          {{"code", "preview_pending"}});
        try {
            AIPrintAssistant::ModelOperation op{ai_model_context(*plater, false).id, operation, object_id, "", parameters};
            out = ai_run_native_model_tool(*plater, op);
            session.reset();
        } catch (const Automation::ToolFailure&) {
            throw;
        } catch (const std::exception& ex) {
            throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
        }
    });
    return out;
}

void copy_if_present(const json& src, json& dst, const char* key)
{
    if (src.contains(key))
        dst[key] = src[key];
}

const json kVec3Schema{{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};
const json kVec2Schema{{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}};
const json kPreviewProp{{"type", "boolean"}, {"default", false}, {"description", "If true, record into shared AI Live Preview instead of direct commit."}};

} // namespace

void register_ai_model_tools(Automation::CommandCatalog& catalog)
{
    // ---- Objects group (+8 non-overlapping tools) ----
    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_set_part_type";
        cmd.title        = "Convert object sub-part role";
        cmd.group        = "Objects";
        cmd.description  = "Convert an existing volume/part role to model part, negative volume, parameter modifier, support blocker, or support enforcer.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "volume_id", "type"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"volume_id", {{"type", "string"}, {"minLength", 1}}},
                 {"type", {{"type", "string"}, {"enum", json::array({"part", "negative", "modifier", "support_blocker", "support_enforcer"})}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json res = run_model_op(ctx, "set_part_type", args.at("object_id").get<std::string>(), args.at("volume_id").get<std::string>(),
                                    {{"type", args.at("type")}}, args.value("preview", false), "Set part type (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_text";
        cmd.title        = "Add or edit embossed/engraved 3D text on an object";
        cmd.group        = "Objects";
        cmd.description  = "Add editable native raised/engraved text on a flat surface (omit volume_id), or replace an existing native text part (pass volume_id).";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "text", "face", "height_mm", "depth_mm"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"volume_id", {{"type", "string"}, {"description", "Existing text volume_id to edit; omit to add a new text part."}}},
                 {"text", {{"type", "string"}, {"minLength", 1}, {"maxLength", 256}}},
                 {"face", {{"type", "string"}, {"enum", json::array({"top", "bottom", "front", "back", "left", "right"})}}},
                 {"height_mm", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 200}}},
                 {"depth_mm", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 50}}},
                 {"bold", {{"type", "boolean"}, {"default", true}}},
                 {"mode", {{"type", "string"}, {"enum", json::array({"raised", "engraved"})}, {"default", "raised"}}},
                 {"offset_mm", kVec2Schema},
                 {"rotation_degrees", {{"type", "number"}, {"minimum", -360}, {"maximum", 360}}},
                 {"instance_id", {{"type", "string"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            const std::string vol_id = args.value("volume_id", std::string{});
            const std::string op     = vol_id.empty() ? "add_text" : "edit_text";
            json              params{
                {"text", args.at("text")},
                {"face", args.at("face")},
                {"height_mm", args.at("height_mm")},
                {"depth_mm", args.at("depth_mm")},
            };
            for (const char* k : {"bold", "mode", "offset_mm", "rotation_degrees", "instance_id"})
                copy_if_present(args, params, k);
            json res = run_model_op(ctx, op, args.at("object_id").get<std::string>(), vol_id, params,
                                    args.value("preview", false), vol_id.empty() ? "Add text (MCP)" : "Edit text (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_paint_surface";
        cmd.title        = "Paint mesh facets for color, support, seam, or fuzzy skin";
        cmd.group        = "Objects";
        cmd.description  = "Paint whole mesh triangles selected by face direction and/or world bounding box on color, support, seam, or fuzzy_skin channels.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "channel", "state", "face"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"volume_id", {{"type", "string"}, {"description", "Part volume_id (optional when object has a sole volume)."}}},
                 {"channel", {{"type", "string"}, {"enum", json::array({"color", "support", "seam", "fuzzy_skin"})}}},
                 {"state", {{"type", "string"}, {"enum", json::array({"paint", "enforce", "block", "erase"})}}},
                 {"face", {{"type", "string"}, {"enum", json::array({"all", "top", "bottom", "front", "back", "left", "right"})}}},
                 {"angle_degrees", {{"type", "number"}, {"minimum", 0}, {"maximum", 90}}},
                 {"box_min_mm", kVec3Schema},
                 {"box_max_mm", kVec3Schema},
                 {"filament_id", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}},
                 {"instance_id", {{"type", "string"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{
                {"channel", args.at("channel")},
                {"state", args.at("state")},
                {"face", args.at("face")},
            };
            for (const char* k : {"angle_degrees", "box_min_mm", "box_max_mm", "filament_id", "instance_id"})
                copy_if_present(args, params, k);
            json res = run_model_op(ctx, "paint_surface", args.at("object_id").get<std::string>(), args.value("volume_id", std::string{}),
                                    params, args.value("preview", false), "Paint surface (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_boolean";
        cmd.title        = "Boolean union, difference, or intersection between object parts";
        cmd.group        = "Objects";
        cmd.description  = "Combine two parts of the same object via union, difference, or intersection (consumes other_volume_id).";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "volume_id", "other_volume_id", "mode"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"volume_id", {{"type", "string"}, {"minLength", 1}}},
                 {"other_volume_id", {{"type", "string"}, {"minLength", 1}}},
                 {"mode", {{"type", "string"}, {"enum", json::array({"union", "difference", "intersection"})}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{
                {"other_volume_id", args.at("other_volume_id")},
                {"mode", args.at("mode")},
            };
            json res = run_model_op(ctx, "boolean", args.at("object_id").get<std::string>(), args.at("volume_id").get<std::string>(),
                                    params, args.value("preview", false), "Boolean parts (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_simplify";
        cmd.title        = "Simplify object part mesh triangles";
        cmd.group        = "Objects";
        cmd.description  = "Reduce a part mesh's triangle count by reduction_percent (1..95) using quadric edge collapse.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "reduction_percent"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"volume_id", {{"type", "string"}, {"description", "Part volume_id (optional when object has a sole volume)."}}},
                 {"reduction_percent", {{"type", "number"}, {"minimum", 1}, {"maximum", 95}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json res = run_model_op(ctx, "simplify", args.at("object_id").get<std::string>(), args.value("volume_id", std::string{}),
                                    {{"reduction_percent", args.at("reduction_percent")}}, args.value("preview", false),
                                    "Simplify mesh (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_cut";
        cmd.title        = "Cut an object with a world-space plane";
        cmd.group        = "Objects";
        cmd.description  = "Slice an object along a world-space plane defined by position_mm and normal, keeping both, upper, or lower pieces.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "position_mm", "normal", "keep"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"position_mm", kVec3Schema},
                 {"normal", kVec3Schema},
                 {"keep", {{"type", "string"}, {"enum", json::array({"both", "upper", "lower"})}}},
                 {"instance_id", {{"type", "string"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{
                {"position_mm", args.at("position_mm")},
                {"normal", args.at("normal")},
                {"keep", args.at("keep")},
            };
            copy_if_present(args, params, "instance_id");
            json res = run_model_op(ctx, "cut", args.at("object_id").get<std::string>(), "", params, args.value("preview", false),
                                    "Cut object (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_add_feature_modifier";
        cmd.title        = "Create a feature-targeted local parameter modifier";
        cmd.group        = "Objects";
        cmd.description  = "Build a box or conforming mesh modifier around a cached feature_id from model_features_detect and apply local per-region settings.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "feature_id", "shape", "settings"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"feature_id", {{"type", "string"}, {"minLength", 1}}},
                 {"shape", {{"type", "string"}, {"enum", json::array({"box", "mesh"})}}},
                 {"margin_mm", {{"type", "number"}, {"minimum", 0}, {"maximum", 20}}},
                 {"settings", {{"type", "object"}}},
                 {"name", {{"type", "string"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{
                {"feature_id", args.at("feature_id")},
                {"shape", args.at("shape")},
                {"settings", args.at("settings")},
            };
            for (const char* k : {"margin_mm", "name"})
                copy_if_present(args, params, k);
            json res = run_model_op(ctx, "add_feature_modifier", args.at("object_id").get<std::string>(), "", params,
                                    args.value("preview", false), "Add feature modifier (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "object_set_modifier_settings";
        cmd.title        = "Edit settings on an existing modifier volume";
        cmd.group        = "Objects";
        cmd.description  = "Update or clear (with null) per-region settings on a modifier volume_id.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id", "volume_id", "settings"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}}},
                 {"volume_id", {{"type", "string"}, {"minLength", 1}}},
                 {"settings", {{"type", "object"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json res = run_model_op(ctx, "set_modifier_settings", args.at("object_id").get<std::string>(),
                                    args.at("volume_id").get<std::string>(), {{"settings", args.at("settings")}},
                                    args.value("preview", false), "Set modifier settings (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    // ---- Filament group (+2 non-overlapping tools) ----
    {
        Automation::NativeCommand cmd;
        cmd.key          = "filament_create_mix";
        cmd.title        = "Create a Snapmaker mixed filament recipe";
        cmd.group        = "Filament";
        cmd.description  = "Create a Snapmaker mixed filament recipe from physical components and percentages, supporting layer_cycle/simple/gradient and optional object assignment.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"components", "percentages"})},
            {"properties",
             {
                 {"components", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}}, {"minItems", 2}, {"maxItems", 16}}},
                 {"percentages", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}}, {"minItems", 2}, {"maxItems", 16}}},
                 {"distribution", {{"type", "string"}, {"enum", json::array({"layer_cycle", "simple"})}}},
                 {"pattern", {{"type", "string"}}},
                 {"gradient", {{"type", "boolean"}}},
                 {"gradient_start_percent", {{"type", "number"}, {"minimum", 0}, {"maximum", 100}}},
                 {"gradient_end_percent", {{"type", "number"}, {"minimum", 0}, {"maximum", 100}}},
                 {"object_id", {{"type", "string"}}},
                 {"volume_id", {{"type", "string"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{
                {"components", args.at("components")},
                {"percentages", args.at("percentages")},
            };
            for (const char* k : {"distribution", "pattern", "gradient", "gradient_start_percent", "gradient_end_percent"})
                copy_if_present(args, params, k);
            json res = run_model_op(ctx, "create_mix", args.value("object_id", std::string{}), args.value("volume_id", std::string{}),
                                    params, args.value("preview", false), "Create mixed filament (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "filament_match_color";
        cmd.title        = "Solve and create a mixed filament matching a target RGB colour";
        cmd.group        = "Filament";
        cmd.description  = "Solve a Snapmaker color-mixing recipe from loaded physical filaments to match target #RRGGBB and optionally assign it to object_id/volume_id.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"color"})},
            {"properties",
             {
                 {"color", {{"type", "string"}, {"minLength", 7}, {"maxLength", 7}, {"description", "Target #RRGGBB hex colour."}}},
                 {"min_component_percent", {{"type", "integer"}, {"minimum", 0}, {"maximum", 50}}},
                 {"max_component_percent", {{"type", "integer"}, {"minimum", 50}, {"maximum", 100}}},
                 {"object_id", {{"type", "string"}}},
                 {"volume_id", {{"type", "string"}}},
                 {"preview", kPreviewProp},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{{"color", args.at("color")}};
            for (const char* k : {"min_component_percent", "max_component_percent"})
                copy_if_present(args, params, k);
            json res = run_model_op(ctx, "match_color", args.value("object_id", std::string{}), args.value("volume_id", std::string{}),
                                    params, args.value("preview", false), "Match color mix (MCP)");
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    // ---- View & Plate groups (+2 native handoff tools) ----
    {
        Automation::NativeCommand cmd;
        cmd.key          = "gizmo_open";
        cmd.title        = "Open an interactive 3D gizmo editor or native tool dialog";
        cmd.group        = "View";
        cmd.description  = "Hand off to a native 3D interactive editor (move, rotate, scale, lay_flat, cut, boolean, supports, seam, fuzzy_skin, color_paint, text, svg, measure, assembly, simplify, brim_ears, variable_layers, color_mixing, repair).";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"editor"})},
            {"properties",
             {
                 {"editor",
                  {{"type", "string"},
                   {"enum", json::array({"move", "rotate", "scale", "lay_flat", "cut", "boolean", "supports", "seam", "fuzzy_skin",
                                         "color_paint", "text", "svg", "measure", "assembly", "simplify", "brim_ears", "variable_layers",
                                         "color_mixing", "repair"})}}},
                 {"object_id", {{"type", "string"}}},
                 {"instance_id", {{"type", "string"}}},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json params{{"editor", args.at("editor")}};
            copy_if_present(args, params, "instance_id");
            json res = run_native_handoff(ctx, "open_editor", args.value("object_id", std::string{}), params);
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "plater_native_action";
        cmd.title        = "Run native selection arrangement/merge/fill-bed actions";
        cmd.group        = "Plate";
        cmd.description  = "Dispatch native workspace actions not covered by dedicated tools: merge_objects, split_instances, fill_bed, or fit_to_bed.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"action"})},
            {"properties",
             {
                 {"action", {{"type", "string"}, {"enum", json::array({"merge_objects", "split_instances", "fill_bed", "fit_to_bed"})}}},
                 {"object_id", {{"type", "string"}}},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json res = run_native_handoff(ctx, "native_action", args.value("object_id", std::string{}), {{"action", args.at("action")}});
            return Automation::ToolResult::ok(std::move(res));
        };
        catalog.add(std::move(cmd));
    }
}

}}} // namespace Slic3r::GUI::Mcp
