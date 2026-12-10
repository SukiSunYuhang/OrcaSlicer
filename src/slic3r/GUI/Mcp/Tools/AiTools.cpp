#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/ai_assistant/AIGeneratedModel.hpp"
#include "libslic3r/ai_assistant/AIKnowledgeBase.hpp"
#include "libslic3r/ai_assistant/AIModelFeatures.hpp"
#include "libslic3r/ai_assistant/AIModelTools.hpp"
#include "libslic3r/ai_assistant/AIPrintAssistant.hpp"
#include "libslic3r/ai_assistant/AISliceTools.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/AIModelTools.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Operations/AiPreviewOps.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/AIOpenSCAD.hpp"
#include "slic3r/Utils/AIPrintAssistantProvider.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

template <class Fn>
json run_ai_plater_ui(Automation::ToolContext& ctx, Automation::CommandGuard guard, Fn&& fn)
{
    json out;
    ctx.run_ui(guard, [&] {
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
        try {
            out = fn(*plater);
        } catch (const Automation::ToolFailure&) {
            throw;
        } catch (const std::exception& ex) {
            throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
        }
    });
    return out;
}

AIPrintAssistant::Scope parse_ai_scope(const std::string& scope)
{
    if (scope.empty() || scope == "object")
        return AIPrintAssistant::Scope::Object;
    if (scope == "process")
        return AIPrintAssistant::Scope::Process;
    if (scope == "filament")
        return AIPrintAssistant::Scope::Filament;
    throw Automation::ToolFailure("scope must be 'object', 'process', or 'filament'", {{"code", "invalid_arguments"}});
}

json preview_snapshot_json(const Ops::PreviewStatusSnapshot& snap)
{
    json out{
        {"state", snap.state},
        {"steps", snap.steps},
        {"can_apply", snap.can_apply},
        {"can_dismiss", snap.can_dismiss},
        {"can_revert", snap.can_revert},
    };
    if (!snap.changed_by.empty())
        out["changed_by"] = snap.changed_by;
    return out;
}

} // namespace

void register_ai_tools(Automation::CommandCatalog& catalog)
{
    {
        Automation::NativeCommand cmd;
        cmd.key          = "knowledge_search";
        cmd.title        = "Search Snapmaker printing knowledge base";
        cmd.group        = "AI";
        cmd.description  = "Search bundled Snapmaker machine specifications, calibration, materials, error codes, and print-failure troubleshooting knowledge.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = AIPrintAssistant::knowledge_query_schema();
        cmd.run          = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out;
            ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
                try {
                    out = ai_search_knowledge(args);
                } catch (const std::exception& ex) {
                    throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
                }
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "model_features_detect";
        cmd.title        = "Detect geometric printing features on an object";
        cmd.group        = "AI";
        cmd.description  = "Detect pre-slice geometric printing features (overhangs, bridges, floating areas, thin walls, holes, narrow gaps, flat tops, sharp edges, etc.) on an active-plate object.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}, {"description", "Model object ID on the active plate."}}},
                 {"kinds", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Optional list of feature kinds to filter."}}},
                 {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 50}, {"default", 8}, {"description", "Maximum features per kind (1..50)."}}},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            std::unique_ptr<AIFeatureDetection> detector;
            ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
                Plater* plater = wxGetApp().plater();
                if (plater == nullptr)
                    throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
                try {
                    detector = std::make_unique<AIFeatureDetection>(*plater, args);
                } catch (const std::exception& ex) {
                    throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
                }
            });

            while (!detector->done()) {
                if (ctx.is_cancelled()) {
                    detector->cancel();
                    return Automation::ToolResult::error("Cancelled", {{"code", "cancelled"}});
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }

            json out;
            ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
                try {
                    out = detector->take();
                } catch (const std::exception& ex) {
                    throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
                }
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "slice_context_get";
        cmd.title        = "Inspect current plate slice and Z-height toolpath band";
        cmd.group        = "AI";
        cmd.description  = "Inspect active-plate slice freshness, extrusion breakdown, print warnings, and optionally sample toolpaths around height_mm.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = AIPrintAssistant::slice_query_schema();
        cmd.run          = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Inspect,
                                        [&](Plater& plater) { return ai_read_slice_tool(plater, "get_slice_context", args); });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "gcode_read";
        cmd.title        = "Read bounded lines from active slice G-code";
        cmd.group        = "AI";
        cmd.description  = "Read a numbered excerpt (up to 200 lines / 64 KiB) from the active plate's current slice G-code verified by slice_id.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = AIPrintAssistant::gcode_query_schema();
        cmd.run          = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Inspect,
                                        [&](Plater& plater) { return ai_read_slice_tool(plater, "read_gcode", args); });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "model_get_source";
        cmd.title        = "Read OpenSCAD source of a generated object";
        cmd.group        = "AI";
        cmd.description  = "Read the recorded OpenSCAD code and name of an AI-generated object created during the current session.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"object_id"})},
            {"properties",
             {
                 {"object_id", {{"type", "string"}, {"minLength", 1}, {"description", "ID of the generated object."}}},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Inspect,
                                        [&](Plater& plater) { return ai_model_source(plater, args); });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "model_generate_openscad";
        cmd.title        = "Generate or rebuild a 3D model from OpenSCAD code";
        cmd.group        = "AI";
        cmd.description  = "Execute sandboxed OpenSCAD code (no external file imports/includes) and add or rebuild the mesh on the active build plate.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.read_only    = false;
        json gen_schema  = AIPrintAssistant::generate_model_schema();
        gen_schema["properties"]["preview"] = {{"type", "boolean"},
                                               {"default", false},
                                               {"description", "If true, record into shared AI Live Preview instead of direct commit."}};
        cmd.input_schema = std::move(gen_schema);
        cmd.run          = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            const bool preview = args.value("preview", false);
            AIPrintAssistant::GenerateModelRequest req;
            try {
                json parse_args = args;
                parse_args.erase("preview");
                req = AIPrintAssistant::parse_generate_model(parse_args);
                AIPrintAssistant::check_openscad_code(req.code);
            } catch (const std::exception& ex) {
                return Automation::ToolResult::error(ex.what(), {{"code", "invalid_arguments"}});
            }

            const auto openscad = AIPrintAssistant::find_openscad();
            if (openscad.empty())
                return Automation::ToolResult::error("OpenSCAD executable was not found for model_generate_openscad",
                                                     {{"code", "openscad_missing"}});

            std::string volume_id;
            if (!req.object_id.empty()) {
                ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
                    Plater* plater = wxGetApp().plater();
                    if (plater == nullptr)
                        throw Automation::ToolFailure("Plater is not available", {{"code", "no_plater"}});
                    try {
                        const auto& part = ai_generated_part(*plater, req.object_id);
                        volume_id        = std::to_string(part.id().id);
                    } catch (const std::exception& ex) {
                        throw Automation::ToolFailure(ex.what(), {{"code", "ai_tool_error"}});
                    }
                });
            }

            AIPrintAssistant::OpenSCADRun runner(req.code, openscad);
            while (!runner.done()) {
                if (ctx.is_cancelled()) {
                    runner.cancel();
                    return Automation::ToolResult::error("Cancelled", {{"code", "cancelled"}});
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }

            auto outcome = runner.take();
            if (!outcome.ok)
                return Automation::ToolResult::error(outcome.error.empty() ? "OpenSCAD generation failed" : outcome.error,
                                                     {{"code", "openscad_failed"}, {"messages", outcome.messages}});

            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Mutate, [&](Plater& plater) -> json {
                if (!volume_id.empty()) {
                    const auto& part = ai_generated_part(plater, req.object_id);
                    if (std::to_string(part.id().id) != volume_id)
                        throw std::runtime_error("The target model changed while OpenSCAD was running.");
                }
                std::optional<Vec3d> plate_center;
                if (auto* plate = plater.get_partplate_list().get_curr_plate())
                    plate_center = plate->get_center_origin();
                auto edit = AIPrintAssistant::prepare_generated_model(plater.model(), std::move(outcome.mesh), req, volume_id, plate_center);
                const std::string obj_id = edit.result.at("object_id").get<std::string>();
                const std::string vol_id = edit.result.at("volume_id").get<std::string>();
                auto&             session = plater.ai_preview_session();
                const std::string snap    = volume_id.empty() ? "Add generated model (MCP)" : "Rebuild generated model (MCP)";
                if (preview || (session.pending() && session.steps() > 0)) {
                    session.begin_or_continue(plater);
                    {
                        Plater::SuppressSnapshots suppress(&plater);
                        ai_commit_model_edit(plater, std::move(edit), snap);
                    }
                    session.record_step(plater);
                } else {
                    ai_commit_model_edit(plater, std::move(edit), snap);
                    if (session.has_preview())
                        session.reset();
                }

                json   size_mm   = json::array();
                size_t triangles = 0;
                for (const auto* candidate : plater.model().objects) {
                    if (std::to_string(candidate->id().id) == obj_id) {
                        const auto size  = candidate->instance_bounding_box(0).size();
                        auto       tenth = [](double v) { return std::round(v * 10.) / 10.; };
                        size_mm          = json::array({tenth(size.x()), tenth(size.y()), tenth(size.z())});
                        for (const auto* part : candidate->volumes) {
                            if (std::to_string(part->id().id) == vol_id) {
                                triangles = part->mesh().facets_count();
                                ai_generated_models().record(*part, req.name, req.code);
                                break;
                            }
                        }
                        break;
                    }
                }
                json res{
                    {"status", volume_id.empty() ? "imported" : "rebuilt"},
                    {"object_id", obj_id},
                    {"volume_id", vol_id},
                    {"name", req.name},
                    {"size_mm", std::move(size_mm)},
                    {"triangles", triangles},
                    {"summary", std::move(outcome.summary)},
                    {"messages", std::move(outcome.messages)},
                    {"seconds", outcome.seconds},
                };
                if (session.pending())
                    res["preview_steps"] = session.steps();
                return res;
            });
            if (!outcome.view_png_base64.empty()) {
                out["rendered_view"] = "Attached: rendered view of the generated mesh.";
                return Automation::ToolResult::ok_with_image(std::move(out), "image/png", std::move(outcome.view_png_base64));
            }
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "ai_context_snapshot";
        cmd.title        = "Capture complete AI model, settings, and preview snapshot";
        cmd.group        = "AI";
        cmd.description  = "Capture stable object/part/instance model_context, scoped print_context (with read_only and keep_default_settings), and live preview status.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"properties",
             {
                 {"scope", {{"type", "string"}, {"enum", json::array({"object", "process", "filament"})}, {"default", "object"}, {"description", "Settings edit scope."}}},
                 {"object_id", {{"type", "string"}, {"description", "Optional target object ID when scope='object'."}}},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            const AIPrintAssistant::Scope scope     = parse_ai_scope(args.value("scope", std::string("object")));
            const std::string             object_id = args.value("object_id", std::string{});
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Inspect, [&](Plater& plater) -> json {
                json result{
                    {"model_context", ai_model_context(plater, false).data},
                    {"preview", preview_snapshot_json(plater.ai_preview_session().status(plater))},
                    {"keep_default_settings", AIPrintAssistant::keep_default_settings()},
                };
                try {
                    result["print_context"] = Ops::ai_capture_print_context(plater, scope, object_id, /*inspect=*/true).public_context;
                } catch (const std::exception& ex) {
                    result["settings_unavailable"] = ex.what();
                }
                return result;
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "settings_propose";
        cmd.title        = "Validate and apply protected AI print setting changes";
        cmd.group        = "AI";
        cmd.description  = "Apply validated print setting changes under Object, Process, or Filament scope (printer settings stay read-only), enforcing 18 keep_default protections without blocking UI dialogs.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.read_only    = false;
        cmd.input_schema = json{
            {"type", "object"},
            {"additionalProperties", false},
            {"required", json::array({"changes"})},
            {"properties",
             {
                 {"scope", {{"type", "string"}, {"enum", json::array({"object", "process", "filament"})}, {"default", "object"}, {"description", "Target settings scope ('object', 'process', or 'filament')."}}},
                 {"object_id", {{"type", "string"}, {"description", "Target object_id when scope='object' (inferred if plate has a sole object)."}}},
                 {"changes",
                  {{"type", "array"},
                   {"minItems", 1},
                   {"description", "Array of {key, value} setting updates matching catalog types."},
                   {"items",
                    {{"type", "object"},
                     {"additionalProperties", false},
                     {"required", json::array({"key", "value"})},
                     {"properties",
                      {
                          {"key", {{"type", "string"}, {"minLength", 1}}},
                          {"value", {{"description", "Typed setting value matching catalog definition."}}},
                      }}}}}},
                 {"confirm_keep_default",
                  {{"type", "array"},
                   {"items", {{"type", "string"}}},
                   {"description", "List of keep_default setting keys explicitly approved by the user to override."}}},
                 {"preview", {{"type", "boolean"}, {"default", false}, {"description", "If true, record into shared AI Live Preview instead of direct commit."}}},
                 {"explanation", {{"type", "string"}, {"description", "Optional summary of why these changes are proposed."}}},
             }},
        };
        cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
            const AIPrintAssistant::Scope scope       = parse_ai_scope(args.value("scope", std::string("object")));
            const std::string             object_id   = args.value("object_id", std::string{});
            const bool                    preview     = args.value("preview", false);
            const std::string             explanation = args.value("explanation", std::string("Applied via MCP settings_propose."));
            t_config_option_keys          confirmed;
            if (args.contains("confirm_keep_default") && args["confirm_keep_default"].is_array()) {
                for (const auto& item : args["confirm_keep_default"])
                    if (item.is_string())
                        confirmed.push_back(item.get<std::string>());
            }

            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Mutate, [&](Plater& plater) -> json {
                ModelObject* target_obj = nullptr;
                const auto   context    = Ops::ai_capture_print_context(plater, scope, object_id, /*inspect=*/false, {}, &target_obj);
                const json   doc{
                    {"schema_version", 1},
                    {"context_id", context.id},
                    {"object_id", context.public_context.at("object_id")},
                    {"outcome", "propose_changes"},
                    {"explanation", explanation},
                    {"changes", args.at("changes")},
                };
                const auto proposal = AIPrintAssistant::parse_proposal(doc.dump());

                const auto blocked_defaults = AIPrintAssistant::keep_default_changes(context, proposal);
                t_config_option_keys missing;
                for (const auto& k : blocked_defaults) {
                    if (std::find(confirmed.begin(), confirmed.end(), k) == confirmed.end())
                        missing.push_back(k);
                }
                if (!missing.empty()) {
                    throw Automation::ToolFailure(
                        "One or more settings are marked keep_default. Re-call with confirm_keep_default containing those keys after user approval.",
                        {{"code", "keep_default_confirmation_required"}, {"keys", missing}});
                }

                AIPrintAssistant::Transaction tx;
                auto candidate = AIPrintAssistant::prepare_apply(context, proposal, tx, confirmed);
                if (scope != AIPrintAssistant::Scope::Object) {
                    PresetBundle staged(*wxGetApp().preset_bundle);
                    auto&        presets = scope == AIPrintAssistant::Scope::Process ? staged.prints : staged.filaments;
                    presets.get_edited_preset().config = candidate;
                    const auto errors                  = staged.full_config().validate(true);
                    if (!errors.empty())
                        throw std::runtime_error("Preset validation failed for " + errors.begin()->first + ": " + errors.begin()->second);
                }

                if (preview) {
                    plater.ai_preview_session().begin_or_continue(plater);
                    {
                        Plater::SuppressSnapshots suppress(&plater);
                        if (scope == AIPrintAssistant::Scope::Object)
                            Ops::ai_commit_object_settings(plater, *target_obj, std::move(candidate), "Preview AI print settings (MCP)");
                        else
                            Ops::ai_commit_preset_settings(plater, scope, std::move(candidate));
                    }
                    plater.ai_preview_session().record_step(plater);
                } else {
                    if (scope == AIPrintAssistant::Scope::Object)
                        Ops::ai_commit_object_settings(plater, *target_obj, std::move(candidate), "Apply AI print settings (MCP)");
                    else
                        Ops::ai_commit_preset_settings(plater, scope, std::move(candidate));
                }

                json applied = json::object();
                for (const auto& k : tx.changed_keys)
                    applied[k] = AIPrintAssistant::setting_value(proposal.changes, k);
                return {
                    {"status", preview ? "preview_updated" : "applied"},
                    {"scope", AIPrintAssistant::scope_name(scope)},
                    {"object_id", context.public_context.at("object_id")},
                    {"changed_keys", tx.changed_keys},
                    {"applied", std::move(applied)},
                    {"preview", preview_snapshot_json(plater.ai_preview_session().status(plater))},
                };
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "preview_status";
        cmd.title        = "Inspect shared AI Live Preview transaction state";
        cmd.group        = "AI";
        cmd.description  = "Query whether an AI Live Preview transaction is none, pending, applied, or changed_manually, including accumulated step count.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Inspect;
        cmd.read_only    = true;
        cmd.idempotent   = true;
        cmd.input_schema = json{{"type", "object"}, {"additionalProperties", false}, {"properties", json::object()}};
        cmd.run          = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Inspect, [&](Plater& plater) {
                return preview_snapshot_json(plater.ai_preview_session().status(plater));
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "preview_apply";
        cmd.title        = "Accept pending AI Live Preview changes";
        cmd.group        = "AI";
        cmd.description  = "Commit all accumulated steps in the active pending AI Live Preview transaction (remains revertible until subsequent external edits).";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.read_only    = false;
        cmd.input_schema = json{{"type", "object"}, {"additionalProperties", false}, {"properties", json::object()}};
        cmd.run          = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Mutate, [&](Plater& plater) {
                auto& session = plater.ai_preview_session();
                if (!session.accept(plater))
                    throw Automation::ToolFailure("No active Live Preview to apply.", {{"code", "no_active_preview"}});
                json res   = preview_snapshot_json(session.status(plater));
                res["ok"]  = true;
                return res;
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "preview_dismiss";
        cmd.title        = "Dismiss pending AI Live Preview and restore checkpoint";
        cmd.group        = "AI";
        cmd.description  = "Restore models, mixed filaments, and presets back to the pre-preview checkpoint if not externally modified.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.read_only    = false;
        cmd.input_schema = json{{"type", "object"}, {"additionalProperties", false}, {"properties", json::object()}};
        cmd.run          = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Mutate, [&](Plater& plater) {
                auto& session = plater.ai_preview_session();
                if (!session.pending())
                    throw Automation::ToolFailure("No pending Live Preview to dismiss.", {{"code", "no_pending_preview"}});
                if (!session.restore(plater))
                    throw Automation::ToolFailure("Live Preview could not be dismissed because the project changed manually.", {{"code", "changed_manually"}});
                json res  = preview_snapshot_json(session.status(plater));
                res["ok"] = true;
                return res;
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }

    {
        Automation::NativeCommand cmd;
        cmd.key          = "preview_revert";
        cmd.title        = "Revert an applied AI Live Preview checkpoint";
        cmd.group        = "AI";
        cmd.description  = "Revert a previously applied AI Live Preview back to its pre-preview checkpoint when no external edits occurred afterward.";
        cmd.listed       = true;
        cmd.guard        = Automation::CommandGuard::Mutate;
        cmd.read_only    = false;
        cmd.input_schema = json{{"type", "object"}, {"additionalProperties", false}, {"properties", json::object()}};
        cmd.run          = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
            json out = run_ai_plater_ui(ctx, Automation::CommandGuard::Mutate, [&](Plater& plater) {
                auto& session = plater.ai_preview_session();
                if (!session.has_preview() || session.pending())
                    throw Automation::ToolFailure("No applied Live Preview is available to revert.", {{"code", "no_applied_preview"}});
                if (!session.restore(plater))
                    throw Automation::ToolFailure("Applied Live Preview can no longer be reverted because the project changed.", {{"code", "changed_manually"}});
                json res  = preview_snapshot_json(session.status(plater));
                res["ok"] = true;
                return res;
            });
            return Automation::ToolResult::ok(std::move(out));
        };
        catalog.add(std::move(cmd));
    }
}

}}} // namespace Slic3r::GUI::Mcp
