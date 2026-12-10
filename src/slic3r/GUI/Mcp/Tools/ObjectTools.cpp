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
}

}}} // namespace Slic3r::GUI::Mcp
