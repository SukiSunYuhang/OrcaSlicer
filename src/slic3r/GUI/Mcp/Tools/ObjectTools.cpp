#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/ai_assistant/AIModelTools.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/AIModelTools.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/AiPreviewOps.hpp"
#include "slic3r/GUI/Operations/ObjectOps.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json object_info_to_json(const Ops::ObjectInfo& o)
{
    json out{
        {"index", o.index},
        {"object_id", o.object_id},
        {"name", o.name},
        {"plate_index", o.plate_index},
        {"instance_count", o.instance_count},
        {"volume_count", o.volume_count},
        {"printable", o.printable},
        {"filament_slot", o.filament_slot},
        {"bounding_box",
         {{"min", json::array({o.bbox_min[0], o.bbox_min[1], o.bbox_min[2]})},
          {"max", json::array({o.bbox_max[0], o.bbox_max[1], o.bbox_max[2]})},
          {"size", json::array({o.bbox_size[0], o.bbox_size[1], o.bbox_size[2]})}}},
        {"position", json::array({o.position[0], o.position[1], o.position[2]})},
        {"rotation_deg", json::array({o.rotation_deg[0], o.rotation_deg[1], o.rotation_deg[2]})},
        {"scale", json::array({o.scale[0], o.scale[1], o.scale[2]})},
    };
    if (!o.parts.empty()) {
        json parts = json::array();
        for (const auto& p : o.parts) {
            parts.push_back(json{
                {"index", p.index},
                {"volume_id", p.volume_id},
                {"name", p.name},
                {"type", p.type},
                {"extruder", p.extruder},
                {"manifold", p.manifold},
            });
        }
        out["parts"] = std::move(parts);
    }
    return out;
}

bool parse_vec3_arg(const json& val, std::array<double, 3>& out)
{
    if (!val.is_array() || val.size() != 3)
        return false;
    for (std::size_t i = 0; i < 3; ++i) {
        if (!val[i].is_number())
            return false;
        out[i] = val[i].get<double>();
    }
    return true;
}

std::string stringify_hr_val(const json& v)
{
    if (v.is_string())
        return v.get<std::string>();
    if (v.is_boolean())
        return v.get<bool>() ? "1" : "0";
    return v.dump();
}

const json kObjectIdProp{{"type", "string"}, {"description", "Stable object_id string (alternative to 0-based index)."}};
const json kPreviewProp{{"type", "boolean"}, {"default", false}, {"description", "If true, record into shared AI Live Preview instead of direct commit."}};

std::size_t resolve_object_index(const json& args)
{
    if (args.contains("index"))
        return args.at("index").get<std::size_t>();
    if (args.contains("object_id") && args["object_id"].is_string()) {
        const std::string id     = args["object_id"].get<std::string>();
        Plater*           plater = wxGetApp().plater();
        if (plater == nullptr)
            throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
        const auto& objects = plater->model().objects;
        for (std::size_t i = 0; i < objects.size(); ++i) {
            if (objects[i] != nullptr && std::to_string(objects[i]->id().id) == id)
                return i;
        }
        throw Automation::ToolFailure("Object not found for object_id: " + id, {{"code", "object_not_found"}});
    }
    throw Automation::ToolFailure("Provide 'index' or 'object_id'.", {{"code", "invalid_arguments"}});
}

template <class Fn>
json run_object_op_with_preview(Automation::ToolContext& ctx, bool preview, Fn&& fn)
{
    json out;
    ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
        if (!preview) {
            out = fn();
            return;
        }
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
        plater->ai_preview_session().begin_or_continue(*plater);
        {
            Plater::SuppressSnapshots suppress(plater);
            out = fn();
        }
        plater->ai_preview_session().record_step(*plater);
        if (out.is_object())
            out["preview_steps"] = plater->ai_preview_session().steps();
    });
    return out;
}

} // namespace

void register_object_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "object_list";
    list_cmd.title       = "List objects in project";
    list_cmd.group       = "Objects";
    list_cmd.description = "List loaded objects with index, plate assignment, transform, bounding box, printable flag, and optional part details.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Inspect;
    list_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"plate_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based plate filter."}}},
             {"include_parts", {{"type", "boolean"}, {"description", "Include sub-volumes/parts breakdown. Default false."}}},
         }},
    };
    list_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<int> plate_idx     = args.contains("plate_index") ? std::optional<int>(args["plate_index"].get<int>()) : std::nullopt;
        const bool               include_parts = args.value("include_parts", false);
        json                     out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_objects(plate_idx, include_parts);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json items = json::array();
            for (const auto& o : res.value())
                items.push_back(object_info_to_json(o));
            out = json{{"count", items.size()}, {"objects", std::move(items)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand select_cmd;
    select_cmd.key         = "object_select";
    select_cmd.title       = "Select objects on plate";
    select_cmd.group       = "Objects";
    select_cmd.description = "Select objects by 0-based indices, select all (all=true), or clear selection (clear=true).";
    select_cmd.listed      = true;
    select_cmd.guard       = Automation::CommandGuard::Mutate;
    select_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"indices", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"description", "0-based object indices to select."}}},
             {"all", {{"type", "boolean"}, {"description", "Select all objects."}}},
             {"clear", {{"type", "boolean"}, {"description", "Clear selection."}}},
         }},
    };
    select_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool               all   = args.value("all", false);
        const bool               clear = args.value("clear", false);
        std::vector<std::size_t> idxs;
        if (args.contains("indices") && args["indices"].is_array()) {
            for (const auto& it : args["indices"]) {
                if (!it.is_number_integer() || it.get<long long>() < 0)
                    return Automation::ToolResult::error("indices must be non-negative integers", {{"code", "invalid_arguments"}});
                idxs.push_back(it.get<std::size_t>());
            }
        }
        if (!all && !clear && idxs.empty())
            return Automation::ToolResult::error("Provide indices, all=true, or clear=true", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::select_objects(idxs, all, clear);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"selected", res.value()}, {"count", res.value().size()}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(select_cmd));

    Automation::NativeCommand add_prim_cmd;
    add_prim_cmd.key         = "object_add_primitive";
    add_prim_cmd.title       = "Add primitive object or sub-part";
    add_prim_cmd.group       = "Objects";
    add_prim_cmd.description = "Add a cube, cylinder, sphere, slab, cone, torus, or wedge primitive (auto-centered on the active plate with bottom at Z=0 when position is omitted), or attach as a part/negative/modifier inside parent_object_id.";
    add_prim_cmd.listed      = true;
    add_prim_cmd.guard       = Automation::CommandGuard::Mutate;
    add_prim_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"shape"})},
        {"properties",
         {
             {"shape", {{"type", "string"}, {"enum", json::array({"cube", "cylinder", "sphere", "slab", "cone", "torus", "wedge"})}, {"description", "Primitive geometry shape."}}},
             {"size_mm",
              {{"description", "Uniform size in mm (number) or [x, y, z] dimensions in mm. Default 20 (or [20, 20, 5] for slab)."},
               {"type", json::array({"number", "array"})}}},
             {"name", {{"type", "string"}, {"description", "Optional display name for the created object or part."}}},
             {"position", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", "Optional [x, y, z] world position in mm. Omit for standalone objects to auto-center on the active build plate with bottom at Z=0; never guess [0,0,0] (plate corner). For multi-part shapes, pass parent_object_id instead of merging separate objects."}}},
             {"parent_object_id", {{"type", "string"}, {"description", "Optional parent object_id to attach as a sub-part instead of creating a new top-level object."}}},
             {"part_type", {{"type", "string"}, {"enum", json::array({"part", "negative", "modifier", "support_blocker", "support_enforcer"})}, {"description", "Part role when parent_object_id is set. Default 'part'."}}},
             {"instance_id", {{"type", "string"}, {"description", "Optional instance_id when placing a sub-part on a specific instance."}}},
             {"preview", {{"type", "boolean"}, {"default", false}, {"description", "If true, record into the AI Live Preview transaction instead of final commit."}}},
         }},
    };
    add_prim_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string shape_str        = args.at("shape").get<std::string>();
        const std::string parent_object_id = args.value("parent_object_id", std::string{});
        const std::string part_type        = args.value("part_type", std::string("part"));
        const std::string instance_id      = args.value("instance_id", std::string{});
        const bool        preview          = args.value("preview", false);

        std::array<double, 3> size_mm = (shape_str == "slab")
            ? std::array<double, 3>{20.0, 20.0, 5.0}
            : std::array<double, 3>{20.0, 20.0, 20.0};
        if (args.contains("size_mm")) {
            const auto& sz = args["size_mm"];
            if (sz.is_number()) {
                const double v = sz.get<double>();
                size_mm        = {v, v, v};
            } else if (!parse_vec3_arg(sz, size_mm)) {
                return Automation::ToolResult::error("size_mm must be a number or 3-element number array [x,y,z]", {{"code", "invalid_arguments"}});
            }
        }
        std::optional<std::array<double, 3>> pos;
        if (args.contains("position")) {
            std::array<double, 3> p{};
            if (!parse_vec3_arg(args["position"], p))
                return Automation::ToolResult::error("position must be [x, y, z]", {{"code", "invalid_arguments"}});
            pos = p;
        }
        const std::string name = args.value("name", std::string{});

        const bool use_ai_engine = preview || !parent_object_id.empty() || shape_str == "cone" || shape_str == "torus" || shape_str == "wedge";
        if (!use_ai_engine) {
            auto shape_res = Ops::parse_primitive_shape(shape_str);
            if (!shape_res)
                return refusal_to_result(shape_res.refusal());
            json out;
            ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
                auto res = Ops::add_primitive_object(shape_res.value(), size_mm, name, pos);
                if (!res)
                    throw refusal_to_failure(res.refusal());
                out = object_info_to_json(res.value());
            });
            return Automation::ToolResult::ok(std::move(out));
        }

        const std::string effective_shape = (shape_str == "slab") ? std::string("cube") : shape_str;
        json params{
            {"shape", effective_shape},
            {"size_mm", json::array({size_mm[0], size_mm[1], size_mm[2]})},
            {"type", part_type},
        };
        if (!name.empty())
            params["name"] = name;
        if (pos.has_value())
            params["position_mm"] = json::array({(*pos)[0], (*pos)[1], (*pos)[2]});
        if (!instance_id.empty())
            params["instance_id"] = instance_id;

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
            try {
                AIPrintAssistant::ModelOperation op{ai_model_context(*plater, false).id, "add_primitive", parent_object_id, "", params};
                auto                             edit = ai_prepare_model_edit(*plater, op);
                out                                   = edit.result;
                if (preview) {
                    plater->ai_preview_session().begin_or_continue(*plater);
                    {
                        Plater::SuppressSnapshots suppress(plater);
                        ai_commit_model_edit(*plater, std::move(edit), "Preview add_primitive (MCP)");
                    }
                    plater->ai_preview_session().record_step(*plater);
                    out["preview_steps"] = plater->ai_preview_session().steps();
                } else {
                    ai_commit_model_edit(*plater, std::move(edit), "Add primitive (MCP)");
                }
            } catch (const Automation::ToolFailure&) {
                throw;
            } catch (const std::exception& ex) {
                throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(add_prim_cmd));

    Automation::NativeCommand del_cmd;
    del_cmd.key         = "object_delete";
    del_cmd.title       = "Delete objects or sub-parts";
    del_cmd.group       = "Objects";
    del_cmd.description = "Delete one or more objects by 0-based indices or object_id, or delete a specific sub-part/modifier via object_id + volume_id.";
    del_cmd.listed      = true;
    del_cmd.destructive = true;
    del_cmd.guard       = Automation::CommandGuard::Mutate;
    del_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"indices", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"minItems", 1}, {"description", "0-based object indices to remove."}}},
             {"object_id", kObjectIdProp},
             {"volume_id", {{"type", "string"}, {"description", "Optional sub-part/modifier volume_id to remove inside object_id."}}},
             {"preview", kPreviewProp},
         }},
    };
    del_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool        preview = args.value("preview", false);
        const std::string obj_id  = args.value("object_id", std::string{});
        const std::string vol_id  = args.value("volume_id", std::string{});
        if (!vol_id.empty()) {
            if (obj_id.empty())
                return Automation::ToolResult::error("object_id is required when volume_id is set", {{"code", "invalid_arguments"}});
            json out = run_object_op_with_preview(ctx, preview, [&]() -> json {
                Plater* plater = wxGetApp().plater();
                if (plater == nullptr)
                    throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
                try {
                    AIPrintAssistant::ModelOperation op{ai_model_context(*plater, false).id, "delete", obj_id, vol_id, json::object()};
                    auto                             edit = ai_prepare_model_edit(*plater, op);
                    json                             res  = edit.result;
                    ai_commit_model_edit(*plater, std::move(edit), "Delete object part (MCP)");
                    return res;
                } catch (const Automation::ToolFailure&) {
                    throw;
                } catch (const std::exception& ex) {
                    throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
                }
            });
            return Automation::ToolResult::ok(std::move(out));
        }

        if (!args.contains("indices") && obj_id.empty())
            return Automation::ToolResult::error("Provide 'indices' or 'object_id'", {{"code", "invalid_arguments"}});

        json out = run_object_op_with_preview(ctx, preview, [&]() -> json {
            std::vector<std::size_t> idxs;
            if (args.contains("indices")) {
                for (const auto& it : args.at("indices"))
                    idxs.push_back(it.get<std::size_t>());
            } else {
                idxs.push_back(resolve_object_index(args));
            }
            auto res = Ops::delete_objects(idxs);
            if (!res)
                throw refusal_to_failure(res.refusal());
            return json{{"deleted_count", res.value()}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(del_cmd));

    Automation::NativeCommand ren_cmd;
    ren_cmd.key         = "object_rename";
    ren_cmd.title       = "Rename an object";
    ren_cmd.group       = "Objects";
    ren_cmd.description = "Rename an object specified by 0-based index or object_id.";
    ren_cmd.listed      = true;
    ren_cmd.guard       = Automation::CommandGuard::Mutate;
    ren_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"name"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"name", {{"type", "string"}, {"minLength", 1}, {"description", "New object name."}}},
             {"preview", kPreviewProp},
         }},
    };
    ren_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string name    = args.at("name").get<std::string>();
        const bool        preview = args.value("preview", false);
        json              out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            auto res = Ops::rename_object(resolve_object_index(args), name);
            if (!res)
                throw refusal_to_failure(res.refusal());
            return object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(ren_cmd));

    Automation::NativeCommand clone_cmd;
    clone_cmd.key         = "object_clone";
    clone_cmd.title       = "Clone an object";
    clone_cmd.group       = "Objects";
    clone_cmd.description = "Duplicate an object cleanly without opening the interactive clone dialog.";
    clone_cmd.listed      = true;
    clone_cmd.guard       = Automation::CommandGuard::Mutate;
    clone_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "Source 0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"copies", {{"type", "integer"}, {"minimum", 1}, {"maximum", 20}, {"description", "Number of clones to create. Default 1."}}},
             {"preview", kPreviewProp},
         }},
    };
    clone_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int  copies  = args.value("copies", 1);
        const bool preview = args.value("preview", false);
        json       out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            auto res = Ops::clone_object(resolve_object_index(args), copies);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json items = json::array();
            for (const auto& o : res.value())
                items.push_back(object_info_to_json(o));
            return json{{"created_count", items.size()}, {"objects", std::move(items)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(clone_cmd));

    Automation::NativeCommand xform_cmd;
    xform_cmd.key         = "object_transform";
    xform_cmd.title       = "Transform object placement, rotation, and scale";
    xform_cmd.group       = "Objects";
    xform_cmd.description = "Translate, set position, rotate (degrees), scale, resize (size_mm), center on bed, or drop an object instance to the build plate.";
    xform_cmd.listed      = true;
    xform_cmd.guard       = Automation::CommandGuard::Mutate;
    xform_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"instance_index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based instance index. Default 0."}}},
             {"translate", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", "Relative [dx, dy, dz] offset in mm."}}},
             {"position", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", "Absolute [x, y, z] position in mm."}}},
             {"rotate_deg", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", "Absolute [rx, ry, rz] Euler rotation in degrees."}}},
             {"scale",
              {{"type", json::array({"number", "array"})},
               {"description", "Uniform scale factor (>0) or [sx, sy, sz] non-uniform scale factors."}}},
             {"size_mm",
              {{"type", json::array({"number", "array"})},
               {"description", "Target absolute size in mm (uniform number or [x, y, z] bounding-box extent)."}}},
             {"drop_to_bed", {{"type", "boolean"}, {"description", "Snap object bottom to bed Z=0 after transform."}}},
             {"center_on_bed", {{"type", "boolean"}, {"description", "Center XY on build plate."}}},
             {"preview", kPreviewProp},
         }},
    };
    xform_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        Ops::ObjectTransformArgs targs;
        targs.drop_to_bed   = args.value("drop_to_bed", false);
        targs.center_on_bed = args.value("center_on_bed", false);
        if (args.contains("instance_index"))
            targs.instance_index = args["instance_index"].get<std::size_t>();
        if (args.contains("translate")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["translate"], v))
                return Automation::ToolResult::error("translate must be [dx, dy, dz]", {{"code", "invalid_arguments"}});
            targs.translate = v;
        }
        if (args.contains("position")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["position"], v))
                return Automation::ToolResult::error("position must be [x, y, z]", {{"code", "invalid_arguments"}});
            targs.position = v;
        }
        if (args.contains("rotate_deg")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["rotate_deg"], v))
                return Automation::ToolResult::error("rotate_deg must be [rx, ry, rz]", {{"code", "invalid_arguments"}});
            targs.rotate_deg = v;
        }
        if (args.contains("scale")) {
            const auto& sc = args["scale"];
            if (sc.is_number()) {
                const double s = sc.get<double>();
                targs.scale    = std::array<double, 3>{s, s, s};
            } else {
                std::array<double, 3> v{};
                if (!parse_vec3_arg(sc, v))
                    return Automation::ToolResult::error("scale must be number or [sx, sy, sz]", {{"code", "invalid_arguments"}});
                targs.scale = v;
            }
        }
        if (args.contains("size_mm")) {
            const auto& sz = args["size_mm"];
            if (sz.is_number()) {
                const double v = sz.get<double>();
                targs.size_mm  = std::array<double, 3>{v, v, v};
            } else {
                std::array<double, 3> v{};
                if (!parse_vec3_arg(sz, v))
                    return Automation::ToolResult::error("size_mm must be number or [x, y, z]", {{"code", "invalid_arguments"}});
                targs.size_mm = v;
            }
        }

        const bool preview = args.value("preview", false);
        json       out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            targs.index = resolve_object_index(args);
            auto res    = Ops::transform_object(targs);
            if (!res)
                throw refusal_to_failure(res.refusal());
            return object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(xform_cmd));

    Automation::NativeCommand mirror_cmd;
    mirror_cmd.key         = "object_mirror";
    mirror_cmd.title       = "Mirror an object along an axis";
    mirror_cmd.group       = "Objects";
    mirror_cmd.description = "Mirror the specified object along the X, Y, or Z axis.";
    mirror_cmd.listed      = true;
    mirror_cmd.guard       = Automation::CommandGuard::Mutate;
    mirror_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"axis"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"axis", {{"type", "string"}, {"enum", json::array({"x", "y", "z"})}, {"description", "Mirror axis: x, y, or z."}}},
             {"preview", kPreviewProp},
         }},
    };
    mirror_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        auto ax_res = Ops::parse_axis(args.at("axis").get<std::string>());
        if (!ax_res)
            return refusal_to_result(ax_res.refusal());
        const bool preview = args.value("preview", false);
        json       out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            auto res = Ops::mirror_object(resolve_object_index(args), ax_res.value());
            if (!res)
                throw refusal_to_failure(res.refusal());
            return object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(mirror_cmd));

    Automation::NativeCommand orient_cmd;
    orient_cmd.key         = "object_auto_orient";
    orient_cmd.title       = "Auto-orient object(s) for printing";
    orient_cmd.group       = "Objects";
    orient_cmd.description = "Run automatic optimal print orientation on the specified object index/object_id or current selection.";
    orient_cmd.listed      = true;
    orient_cmd.guard       = Automation::CommandGuard::Mutate;
    orient_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based object index. Omit to use current selection."}}},
             {"object_id", kObjectIdProp},
             {"preview", kPreviewProp},
         }},
    };
    orient_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool has_target = args.contains("index") || (args.contains("object_id") && args["object_id"].is_string());
        const bool preview    = args.value("preview", false);
        json       out        = run_object_op_with_preview(ctx, preview, [&]() -> json {
            const std::optional<std::size_t> idx = has_target ? std::optional<std::size_t>(resolve_object_index(args)) : std::nullopt;
            auto                             res = Ops::auto_orient_objects(idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            return json{{"oriented_count", res.value()}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(orient_cmd));

    Automation::NativeCommand split_cmd;
    split_cmd.key         = "object_split";
    split_cmd.title       = "Split object into shells or parts";
    split_cmd.group       = "Objects";
    split_cmd.description = "Split a multi-shell object into separate objects (mode='objects') or sub-parts within the object (mode='parts').";
    split_cmd.listed      = true;
    split_cmd.guard       = Automation::CommandGuard::Mutate;
    split_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"mode"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"mode", {{"type", "string"}, {"enum", json::array({"objects", "parts"})}, {"description", "Split mode: 'objects' or 'parts'."}}},
             {"preview", kPreviewProp},
         }},
    };
    split_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string mode    = args.at("mode").get<std::string>();
        const bool        preview = args.value("preview", false);
        json              out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            auto res = Ops::split_object(resolve_object_index(args), mode);
            if (!res)
                throw refusal_to_failure(res.refusal());
            return json{{"split", true}, {"mode", mode}, {"resulting_delta_count", res.value()}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(split_cmd));

    Automation::NativeCommand print_cmd;
    print_cmd.key         = "object_set_printable";
    print_cmd.title       = "Toggle object printability";
    print_cmd.group       = "Objects";
    print_cmd.description = "Enable or disable whether an object (or specific instance) is included in slicing and G-code output.";
    print_cmd.listed      = true;
    print_cmd.guard       = Automation::CommandGuard::Mutate;
    print_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"index", "printable"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"printable", {{"type", "boolean"}, {"description", "True to slice and print; false to skip."}}},
             {"instance_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based instance index."}}},
         }},
    };
    print_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::size_t                idx       = args.at("index").get<std::size_t>();
        const bool                       printable = args.at("printable").get<bool>();
        const std::optional<std::size_t> inst =
            args.contains("instance_index") ? std::optional<std::size_t>(args["instance_index"].get<std::size_t>()) : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_object_printable(idx, printable, inst);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(print_cmd));

    Automation::NativeCommand inst_cmd;
    inst_cmd.key         = "object_set_instances";
    inst_cmd.title       = "Set object instance count";
    inst_cmd.group       = "Objects";
    inst_cmd.description = "Adjust how many instances (copies, 1..64) an object has on the build plate.";
    inst_cmd.listed      = true;
    inst_cmd.guard       = Automation::CommandGuard::Mutate;
    inst_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"index", "count"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}, {"description", "Desired number of instances (1..64)."}}},
         }},
    };
    inst_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::size_t idx   = args.at("index").get<std::size_t>();
        const std::size_t count = args.at("count").get<std::size_t>();
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_object_instances(idx, count);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(inst_cmd));

    Automation::NativeCommand fil_cmd;
    fil_cmd.key         = "object_set_filament";
    fil_cmd.title       = "Assign physical or mixed filament slot to object or part";
    fil_cmd.group       = "Objects";
    fil_cmd.description = "Assign a 1-based physical or mixed filament ID (1..64) to an entire object or a specific sub-part (part_index).";
    fil_cmd.listed      = true;
    fil_cmd.guard       = Automation::CommandGuard::Mutate;
    fil_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"filament_slot"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"filament_slot", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}, {"description", "1-based physical or mixed filament slot/ID."}}},
             {"part_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional 0-based part/volume index."}}},
             {"preview", kPreviewProp},
         }},
    };
    fil_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int                        slot = args.at("filament_slot").get<int>();
        const std::optional<std::size_t> part =
            args.contains("part_index") ? std::optional<std::size_t>(args["part_index"].get<std::size_t>()) : std::nullopt;
        const bool preview = args.value("preview", false);
        json       out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            const std::size_t idx = resolve_object_index(args);
            auto              res = Ops::set_object_filament(idx, slot, part);
            if (res)
                return object_info_to_json(res.value());
            if (res.refusal().code != "slot_out_of_range")
                throw refusal_to_failure(res.refusal());

            // Try assigning as a Snapmaker virtual mixed filament ID.
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr || idx >= plater->model().objects.size() || plater->model().objects[idx] == nullptr)
                throw refusal_to_failure(res.refusal());
            const ModelObject* obj = plater->model().objects[idx];
            std::string        vol_id;
            if (part.has_value()) {
                if (*part >= obj->volumes.size() || obj->volumes[*part] == nullptr)
                    throw refusal_to_failure(res.refusal());
                vol_id = std::to_string(obj->volumes[*part]->id().id);
            }
            try {
                AIPrintAssistant::ModelOperation op{ai_model_context(*plater, false).id, "assign_filament",
                                                    std::to_string(obj->id().id), vol_id, {{"filament_id", slot}}};
                auto                             edit = ai_prepare_model_edit(*plater, op);
                ai_commit_model_edit(*plater, std::move(edit), "Assign mixed filament (MCP)");
                auto updated = Ops::list_objects(std::nullopt, part.has_value());
                if (updated && idx < updated.value().size())
                    return object_info_to_json(updated.value()[idx]);
                return {{"index", idx}, {"filament_slot", slot}};
            } catch (const std::exception& ex) {
                throw Automation::ToolFailure(ex.what(), {{"code", "slot_out_of_range"}});
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(fil_cmd));

    Automation::NativeCommand hr_cmd;
    hr_cmd.key         = "object_set_height_ranges";
    hr_cmd.title       = "Configure object height range overrides";
    hr_cmd.group       = "Objects";
    hr_cmd.description = "Set per-Z-band parameter overrides on an object (pass empty array to clear height ranges).";
    hr_cmd.listed      = true;
    hr_cmd.guard       = Automation::CommandGuard::Mutate;
    hr_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"index", "ranges"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"ranges",
              {{"type", "array"},
               {"description", "Ordered height ranges [{min_z, max_z, values}]; pass [] to clear."},
               {"items",
                {{"type", "object"},
                 {"additionalProperties", false},
                 {"required", json::array({"min_z", "max_z", "values"})},
                 {"properties",
                  {
                      {"min_z", {{"type", "number"}, {"minimum", 0}}},
                      {"max_z", {{"type", "number"}, {"exclusiveMinimum", 0}}},
                      {"values", {{"type", "object"}, {"additionalProperties", true}}},
                  }}}}}},
         }},
    };
    hr_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::size_t                   idx = args.at("index").get<std::size_t>();
        std::vector<Ops::HeightRangeOverride> ranges;
        for (const auto& item : args.at("ranges")) {
            Ops::HeightRangeOverride hr;
            hr.min_z = item.at("min_z").get<double>();
            hr.max_z = item.at("max_z").get<double>();
            const auto& vals = item.at("values");
            if (!vals.is_object() || vals.empty())
                return Automation::ToolResult::error("Each height range 'values' must be a non-empty object", {{"code", "invalid_arguments"}});
            for (const auto& [k, v] : vals.items())
                hr.values.emplace_back(k, stringify_hr_val(v));
            ranges.push_back(std::move(hr));
        }

        std::size_t cnt = 0;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_object_height_ranges(idx, ranges);
            if (!res)
                throw refusal_to_failure(res.refusal());
            cnt = res.value();
        });
        return Automation::ToolResult::ok({{"index", idx}, {"range_count", cnt}});
    };
    catalog.add(std::move(hr_cmd));

    Automation::NativeCommand fix_cmd;
    fix_cmd.key         = "object_fix";
    fix_cmd.title       = "Repair object mesh";
    fix_cmd.group       = "Objects";
    fix_cmd.description = "Rebuild and repair degenerate/reversed facets and open edges on an object's volumes without modal UI.";
    fix_cmd.listed      = true;
    fix_cmd.guard       = Automation::CommandGuard::Mutate;
    fix_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"preview", kPreviewProp},
         }},
    };
    fix_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool preview = args.value("preview", false);
        json       out     = run_object_op_with_preview(ctx, preview, [&]() -> json {
            auto res = Ops::fix_object_mesh(resolve_object_index(args));
            if (!res)
                throw refusal_to_failure(res.refusal());
            const auto& r = res.value();
            return json{
                {"index", r.index},
                {"name", r.name},
                {"manifold", r.manifold},
                {"open_edges", r.open_edges},
                {"edges_fixed", r.edges_fixed},
                {"degenerate_facets", r.degenerate_facets},
                {"facets_removed", r.facets_removed},
                {"facets_reversed", r.facets_reversed},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(fix_cmd));

    Automation::NativeCommand reload_cmd;
    reload_cmd.key         = "object_reload_from_disk";
    reload_cmd.title       = "Reload object from source file";
    reload_cmd.group       = "Objects";
    reload_cmd.description = "Reload an object's mesh from its backing source file on disk.";
    reload_cmd.listed      = true;
    reload_cmd.guard       = Automation::CommandGuard::Mutate;
    reload_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"index"})},
        {"properties", {{"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}}}},
    };
    reload_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::size_t idx = args.at("index").get<std::size_t>();
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::reload_object_from_disk(idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(reload_cmd));

    Automation::NativeCommand lay_cmd;
    lay_cmd.key         = "object_lay_on_face";
    lay_cmd.title       = "Lay object flat on a specified face/normal";
    lay_cmd.group       = "Objects";
    lay_cmd.description = "Rotate an object so the specified face normal vector (or axis direction) rests flat on the build plate Z=0.";
    lay_cmd.listed      = true;
    lay_cmd.guard       = Automation::CommandGuard::Mutate;
    lay_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index."}}},
             {"object_id", kObjectIdProp},
             {"normal", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", "Face normal [x, y, z] to point downward onto bed."}}},
             {"direction", {{"type", "string"}, {"enum", json::array({"+x", "-x", "+y", "-y", "+z", "-z"})}, {"description", "Shorthand axis direction instead of normal."}}},
             {"frame", {{"type", "string"}, {"enum", json::array({"object", "world"})}, {"description", "Coordinate frame of normal/direction. Default 'object'."}}},
             {"instance_index", {{"type", "integer"}, {"minimum", 0}}},
         }},
    };
    lay_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        std::array<double, 3> normal{0.0, 0.0, -1.0};
        if (args.contains("normal")) {
            if (!parse_vec3_arg(args["normal"], normal))
                return Automation::ToolResult::error("'normal' must be a 3-number array [x, y, z]", {{"code", "invalid_arguments"}});
        } else if (args.contains("direction")) {
            const std::string d = args["direction"].get<std::string>();
            if (d == "+x") normal = {1.0, 0.0, 0.0};
            else if (d == "-x") normal = {-1.0, 0.0, 0.0};
            else if (d == "+y") normal = {0.0, 1.0, 0.0};
            else if (d == "-y") normal = {0.0, -1.0, 0.0};
            else if (d == "+z") normal = {0.0, 0.0, 1.0};
            else normal = {0.0, 0.0, -1.0};
        } else {
            return Automation::ToolResult::error("Provide 'normal' [x,y,z] or 'direction'", {{"code", "invalid_arguments"}});
        }
        const bool                     world_frame = args.value("frame", std::string{"object"}) == "world";
        const std::optional<std::size_t> inst_idx  = args.contains("instance_index")
                                                         ? std::optional<std::size_t>(args["instance_index"].get<std::size_t>())
                                                         : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::lay_object_on_face(resolve_object_index(args), normal, world_frame, inst_idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(lay_cmd));

    Automation::NativeCommand meas_cmd;
    meas_cmd.key         = "object_measure";
    meas_cmd.title       = "Measure object geometry and distances";
    meas_cmd.group       = "Objects";
    meas_cmd.description = "Measure exact world bounding box, volume (cm3), triangle count, and optionally distance/gap to another object or between two 3D points.";
    meas_cmd.listed      = true;
    meas_cmd.read_only   = true;
    meas_cmd.idempotent  = true;
    meas_cmd.guard       = Automation::CommandGuard::Inspect;
    meas_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based object index (default 0)."}}},
             {"object_id", kObjectIdProp},
             {"other_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Optional second object index for distance calculation."}}},
             {"point_a", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}}},
             {"point_b", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}}},
         }},
    };
    meas_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<std::size_t> other_idx =
            args.contains("other_index") ? std::optional<std::size_t>(args["other_index"].get<std::size_t>()) : std::nullopt;
        std::optional<std::array<double, 3>> pa, pb;
        if (args.contains("point_a")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["point_a"], v))
                return Automation::ToolResult::error("'point_a' must be [x, y, z]", {{"code", "invalid_arguments"}});
            pa = v;
        }
        if (args.contains("point_b")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["point_b"], v))
                return Automation::ToolResult::error("'point_b' must be [x, y, z]", {{"code", "invalid_arguments"}});
            pb = v;
        }

        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            const std::size_t idx = (args.contains("index") || args.contains("object_id")) ? resolve_object_index(args) : 0;
            auto              res = Ops::measure_object(idx, other_idx, pa, pb);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const auto& m = res.value();
            out = json{
                {"index", m.index},
                {"name", m.name},
                {"bounding_box", {{"min", m.bbox_min}, {"max", m.bbox_max}, {"size", m.bbox_size}}},
                {"center", m.center},
                {"volume_cm3", m.volume_cm3},
                {"triangle_count", m.triangle_count},
            };
            if (m.has_distance) {
                out["distance_mm"] = m.distance_mm;
                out["bbox_gap_mm"] = m.bbox_gap_mm;
                out["delta"]       = m.delta;
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(meas_cmd));

    Automation::NativeCommand brim_cmd;
    brim_cmd.key         = "object_set_brim_ears";
    brim_cmd.title       = "Configure painted brim ears on an object";
    brim_cmd.group       = "Objects";
    brim_cmd.description = "Place or clear painted brim ear points on an object (converting bed [x,y] coordinates into object local space) and optionally enable painted brim_type.";
    brim_cmd.listed      = true;
    brim_cmd.guard       = Automation::CommandGuard::Mutate;
    brim_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}}},
             {"object_id", kObjectIdProp},
             {"clear", {{"type", "boolean"}, {"description", "Remove all brim ears on the object."}}},
             {"enable_painted_brim", {{"type", "boolean"}, {"description", "Set object brim_type='painted' automatically. Default true when points given."}}},
             {"points",
              {{"type", "array"},
               {"items",
                {{"type", "object"},
                 {"required", json::array({"position"})},
                 {"properties",
                  {
                      {"position", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
                      {"radius", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 100}}},
                  }}}}}},
         }},
    };
    brim_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool clear = args.value("clear", false);
        const bool has_pts = args.contains("points");
        if (clear == has_pts)
            return Automation::ToolResult::error("Provide 'points' or 'clear=true' (not both)", {{"code", "invalid_arguments"}});
        std::vector<Ops::BrimEarSpec> pts;
        if (has_pts) {
            for (const auto& p : args.at("points")) {
                const auto& pos = p.at("position");
                if (!pos.is_array() || pos.size() != 2)
                    return Automation::ToolResult::error("Each point requires position=[x, y]", {{"code", "invalid_arguments"}});
                Ops::BrimEarSpec spec;
                spec.position = {pos[0].get<double>(), pos[1].get<double>()};
                if (p.contains("radius"))
                    spec.radius = p["radius"].get<double>();
                pts.push_back(spec);
            }
        }
        const bool enable_painted = args.value("enable_painted_brim", !clear);

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_object_brim_ears(resolve_object_index(args), pts, clear, enable_painted);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json ears = json::array();
            for (const auto& e : res.value().ears)
                ears.push_back(json{{"position", json::array({e[0], e[1], e[2]})}, {"radius", e[3]}});
            out = json{
                {"index", res.value().index},
                {"ears", std::move(ears)},
                {"brim_type", res.value().brim_type},
                {"takes_effect", res.value().takes_effect},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(brim_cmd));

    Automation::NativeCommand vlh_cmd;
    vlh_cmd.key         = "object_set_variable_layer_height";
    vlh_cmd.title       = "Set variable layer height profile";
    vlh_cmd.group       = "Objects";
    vlh_cmd.description = "Compute adaptive variable layer height, smooth an existing profile, or reset an object's layer height profile.";
    vlh_cmd.listed      = true;
    vlh_cmd.guard       = Automation::CommandGuard::Mutate;
    vlh_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"action"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}}},
             {"object_id", kObjectIdProp},
             {"action", {{"type", "string"}, {"enum", json::array({"adaptive", "smooth", "reset"})}}},
             {"quality", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}, {"description", "For action='adaptive': 0 (quality) .. 1 (speed). Default 0.5."}}},
             {"radius", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"description", "For action='smooth': smoothing radius. Default 5."}}},
             {"keep_min", {{"type", "boolean"}, {"description", "For action='smooth': keep minimum layer heights. Default false."}}},
         }},
    };
    vlh_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string  action   = args.at("action").get<std::string>();
        const float        quality  = args.value("quality", 0.5f);
        const unsigned int radius   = args.value("radius", 5u);
        const bool         keep_min = args.value("keep_min", false);
        json               out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_object_variable_layer_height(resolve_object_index(args), action, quality, radius, keep_min);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{
                {"index", res.value().index},
                {"action", res.value().action},
                {"point_count", res.value().point_count},
                {"min_height", res.value().min_height},
                {"max_height", res.value().max_height},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(vlh_cmd));

    Automation::NativeCommand part_add_cmd;
    part_add_cmd.key         = "part_add";
    part_add_cmd.title       = "Add a sub-part or modifier volume to an object";
    part_add_cmd.group       = "Objects";
    part_add_cmd.description = "Add a part, negative volume, modifier, support_enforcer, or support_blocker (from a primitive shape or mesh file path) to an existing ModelObject.";
    part_add_cmd.listed      = true;
    part_add_cmd.guard       = Automation::CommandGuard::Mutate;
    part_add_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"type"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}}},
             {"object_id", kObjectIdProp},
             {"type", {{"type", "string"}, {"enum", json::array({"part", "negative", "modifier", "support_blocker", "support_enforcer"})}}},
             {"shape", {{"type", "string"}, {"enum", json::array({"cube", "cylinder", "sphere", "slab"})}}},
             {"size", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}}},
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Mesh file path (.stl, .3mf, .obj, .step) instead of primitive shape."}}},
             {"position", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}}},
             {"name", {{"type", "string"}}},
         }},
    };
    part_add_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string                   vtype = args.at("type").get<std::string>();
        const std::string                   shape = args.value("shape", std::string{});
        const std::string                   path  = args.value("path", std::string{});
        const std::string                   name  = args.value("name", std::string{});
        std::optional<std::array<double, 3>> size_mm, pos;
        if (args.contains("size")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["size"], v))
                return Automation::ToolResult::error("'size' must be [x, y, z]", {{"code", "invalid_arguments"}});
            size_mm = v;
        }
        if (args.contains("position")) {
            std::array<double, 3> v{};
            if (!parse_vec3_arg(args["position"], v))
                return Automation::ToolResult::error("'position' must be [x, y, z]", {{"code", "invalid_arguments"}});
            pos = v;
        }

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::add_object_part(resolve_object_index(args), vtype, shape, size_mm, path, pos, name);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const auto& r = res.value();
            out           = json{
                {"object_index", r.object_index},
                {"part_index", r.part_index},
                {"volume_id", r.volume_id},
                {"name", r.name},
                {"type", r.type},
                {"part_count", r.part_count},
                {"triangle_count", r.triangle_count},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(part_add_cmd));

    Automation::NativeCommand part_rep_cmd;
    part_rep_cmd.key         = "part_replace";
    part_rep_cmd.title       = "Replace a sub-part's mesh from file";
    part_rep_cmd.group       = "Objects";
    part_rep_cmd.description = "Replace the geometry of an object's sub-part/volume with a new mesh loaded from file while preserving role, config, and placement.";
    part_rep_cmd.listed      = true;
    part_rep_cmd.guard       = Automation::CommandGuard::Mutate;
    part_rep_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}}},
             {"object_id", kObjectIdProp},
             {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based volume/part index. Default 0."}}},
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute path to replacement mesh file."}}},
         }},
    };
    part_rep_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::size_t part_idx = args.value("part", std::size_t{0});
        const std::string path     = args.at("path").get<std::string>();
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::replace_object_part(resolve_object_index(args), part_idx, path);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const auto& r = res.value();
            out           = json{
                {"object_index", r.object_index},
                {"part_index", r.part_index},
                {"volume_id", r.volume_id},
                {"name", r.name},
                {"type", r.type},
                {"triangle_count", r.triangle_count},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(part_rep_cmd));

    Automation::NativeCommand asm_cmd;
    asm_cmd.key         = "object_assemble";
    asm_cmd.title       = "Assemble multiple objects into one multi-part object";
    asm_cmd.group       = "Objects";
    asm_cmd.description = "Merge two or more objects into a single multi-part ModelObject preserving relative transforms and per-part settings.";
    asm_cmd.listed      = true;
    asm_cmd.destructive = true;
    asm_cmd.guard       = Automation::CommandGuard::Mutate;
    asm_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"indices"})},
        {"properties",
         {
             {"indices", {{"type", "array"}, {"minItems", 2}, {"items", {{"type", "integer"}, {"minimum", 0}}}}},
             {"name", {{"type", "string"}, {"description", "Optional merged object name (default 'Assembly')."}}},
         }},
    };
    asm_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        std::vector<std::size_t> indices;
        for (const auto& i : args.at("indices"))
            indices.push_back(i.get<std::size_t>());
        const std::string name = args.value("name", std::string{"Assembly"});
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::assemble_objects(indices, name);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(asm_cmd));

    Automation::NativeCommand drop_cmd;
    drop_cmd.key         = "object_drop";
    drop_cmd.title       = "Drop object(s) to build plate Z=0";
    drop_cmd.group       = "Objects";
    drop_cmd.description = "Drop the specified object(s), selected object(s), or all objects vertically so their lowest vertex rests on Z=0.";
    drop_cmd.listed      = true;
    drop_cmd.guard       = Automation::CommandGuard::Mutate;
    drop_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}}},
             {"object_id", kObjectIdProp},
             {"indices", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}}},
             {"all", {{"type", "boolean"}, {"description", "Drop all objects in the project. Default false."}}},
         }},
    };
    drop_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool               all = args.value("all", false);
        std::vector<std::size_t> indices;
        if (args.contains("indices") && args["indices"].is_array()) {
            for (const auto& i : args["indices"])
                indices.push_back(i.get<std::size_t>());
        }
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            if (indices.empty() && !all && (args.contains("index") || args.contains("object_id")))
                indices.push_back(resolve_object_index(args));
            auto res = Ops::drop_objects(indices, all);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = json{{"moved", res.value() > 0}, {"instances_moved", res.value()}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(drop_cmd));

    Automation::NativeCommand fit_cmd;
    fit_cmd.key         = "object_scale_to_fit";
    fit_cmd.title       = "Scale object uniformly to fit print volume";
    fit_cmd.group       = "Objects";
    fit_cmd.description = "Uniformly scale an object so it fits cleanly inside the active printer build volume minus an optional margin, then drop to Z=0.";
    fit_cmd.listed      = true;
    fit_cmd.guard       = Automation::CommandGuard::Mutate;
    fit_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"index", {{"type", "integer"}, {"minimum", 0}}},
             {"object_id", kObjectIdProp},
             {"margin_mm", {{"type", "number"}, {"minimum", 0}, {"description", "Clearance margin in mm from bed/volume bounds. Default 2.0."}}},
             {"instance_index", {{"type", "integer"}, {"minimum", 0}}},
         }},
    };
    fit_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const double                     margin   = args.value("margin_mm", 2.0);
        const std::optional<std::size_t> inst_idx = args.contains("instance_index")
                                                        ? std::optional<std::size_t>(args["instance_index"].get<std::size_t>())
                                                        : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::scale_object_to_fit(resolve_object_index(args), margin, inst_idx);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = object_info_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(fit_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
