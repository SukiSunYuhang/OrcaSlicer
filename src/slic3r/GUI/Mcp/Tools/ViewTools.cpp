#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>
#include <wx/dialog.h>
#include <wx/toplevel.h>

#include <algorithm>
#include <cctype>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::string lower_ascii_view(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

wxTopLevelWindow* find_target_tlw(const std::string& title_filter)
{
    if (title_filter.empty()) {
        wxWindow* main_win = wxGetApp().mainframe;
        return dynamic_cast<wxTopLevelWindow*>(main_win);
    }
    const std::string want = lower_ascii_view(title_filter);
    for (wxWindow* win : wxTopLevelWindows) {
        if (auto* tlw = dynamic_cast<wxTopLevelWindow*>(win)) {
            if (lower_ascii_view(into_u8(tlw->GetTitle())).find(want) != std::string::npos)
                return tlw;
        }
    }
    return nullptr;
}

} // namespace

void register_view_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand view_set_cmd;
    view_set_cmd.key         = "view_set";
    view_set_cmd.title       = "Control 3D camera view, tab, and activity panel";
    view_set_cmd.group       = "View";
    view_set_cmd.description = "Switch camera direction (iso/top/bottom/front/rear/left/right), switch workspace tab (home/prepare/preview/device), zoom to bed/selection, or toggle Agent Activity panel.";
    view_set_cmd.listed      = true;
    view_set_cmd.guard       = Automation::CommandGuard::Mutate;
    view_set_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"camera",
              {{"type", "string"},
               {"enum", json::array({"iso", "top", "bottom", "front", "rear", "left", "right"})},
               {"description", "Camera preset direction."}}},
             {"tab",
              {{"type", "string"},
               {"enum", json::array({"home", "prepare", "preview", "device"})},
               {"description", "Target MainFrame workspace tab."}}},
             {"zoom_to",
              {{"type", "string"},
               {"enum", json::array({"bed", "selection"})},
               {"description", "Zoom camera to build plate bed or current selection."}}},
             {"activity_panel", {{"type", "boolean"}, {"description", "Show (true) or hide (false) the Agent Activity dock panel."}}},
         }},
    };
    view_set_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        if (args.empty())
            return Automation::ToolResult::error("Provide at least one view option (camera, tab, zoom_to, or activity_panel)",
                                                 {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            GUI_App&   app    = wxGetApp();
            Plater*    plater = app.plater();
            MainFrame* mf     = app.mainframe;
            if (plater == nullptr || mf == nullptr)
                throw Automation::ToolFailure("Main window or plater is not available", {{"code", "no_plater"}});

            if (args.contains("tab") && args["tab"].is_string()) {
                const std::string tab = args["tab"].get<std::string>();
                if (tab == "home")
                    mf->select_tab(MainFrame::tpHome);
                else if (tab == "prepare")
                    mf->select_tab(MainFrame::tp3DEditor);
                else if (tab == "preview")
                    mf->select_tab(MainFrame::tpPreview);
                else if (tab == "device")
                    mf->select_tab(MainFrame::tpMonitor);
            }

            if (args.contains("camera") && args["camera"].is_string()) {
                plater->select_view(args["camera"].get<std::string>());
            }

            if (args.contains("zoom_to") && args["zoom_to"].is_string()) {
                const std::string z = args["zoom_to"].get<std::string>();
                if (GLCanvas3D* canvas = plater->get_current_canvas3D(/*exclude_preview=*/false)) {
                    if (z == "bed")
                        canvas->zoom_to_bed();
                    else if (z == "selection")
                        canvas->zoom_to_selection();
                }
            }

            if (args.contains("activity_panel") && args["activity_panel"].is_boolean()) {
                const bool want = args["activity_panel"].get<bool>();
                if (app.is_agent_activity_panel_shown() != want)
                    app.toggle_agent_activity_panel();
            }

            Camera&     cam = plater->get_camera();
            const Vec3d pos = cam.get_position();
            const Vec3d tgt = cam.get_target();
            out             = json{
                {"active_tab", mf->is_printer_view() ? "device" : (plater->is_preview_shown() ? "preview" : "prepare")},
                {"activity_panel_shown", app.is_agent_activity_panel_shown()},
                {"camera_position", json::array({pos.x(), pos.y(), pos.z()})},
                {"camera_target", json::array({tgt.x(), tgt.y(), tgt.z()})},
                {"camera_zoom", cam.get_zoom()},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(view_set_cmd));

    Automation::NativeCommand view_get_cmd;
    view_get_cmd.key         = "view_get";
    view_get_cmd.title       = "Inspect current camera and workspace view state";
    view_get_cmd.group       = "View";
    view_get_cmd.description = "Return active workspace tab, camera position/target/zoom, and Agent Activity panel visibility.";
    view_get_cmd.listed      = true;
    view_get_cmd.read_only   = true;
    view_get_cmd.idempotent  = true;
    view_get_cmd.guard       = Automation::CommandGuard::Inspect;
    view_get_cmd.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            GUI_App&   app    = wxGetApp();
            Plater*    plater = app.plater();
            MainFrame* mf     = app.mainframe;
            if (plater == nullptr || mf == nullptr)
                throw Automation::ToolFailure("Main window or plater is not available", {{"code", "no_plater"}});

            Camera&     cam = plater->get_camera();
            const Vec3d pos = cam.get_position();
            const Vec3d tgt = cam.get_target();
            out             = json{
                {"active_tab", mf->is_printer_view() ? "device" : (plater->is_preview_shown() ? "preview" : "prepare")},
                {"activity_panel_shown", app.is_agent_activity_panel_shown()},
                {"camera_position", json::array({pos.x(), pos.y(), pos.z()})},
                {"camera_target", json::array({tgt.x(), tgt.y(), tgt.z()})},
                {"camera_zoom", cam.get_zoom()},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(view_get_cmd));

    Automation::NativeCommand win_list_cmd;
    win_list_cmd.key         = "window_list";
    win_list_cmd.title       = "List top-level application windows";
    win_list_cmd.group       = "View";
    win_list_cmd.description = "Enumerate top-level wx windows/dialogs with title, class, visibility, modal state, and screen bounds.";
    win_list_cmd.listed      = true;
    win_list_cmd.read_only   = true;
    win_list_cmd.idempotent  = true;
    win_list_cmd.guard       = Automation::CommandGuard::Inspect;
    win_list_cmd.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            json windows = json::array();
            int  idx     = 0;
            for (wxWindow* win : wxTopLevelWindows) {
                auto* tlw = dynamic_cast<wxTopLevelWindow*>(win);
                if (tlw == nullptr)
                    continue;
                const wxRect rc = tlw->GetScreenRect();
                auto*        dlg = dynamic_cast<wxDialog*>(tlw);
                windows.push_back(json{
                    {"index", idx++},
                    {"title", into_u8(tlw->GetTitle())},
                    {"class", into_u8(wxString(tlw->GetClassInfo()->GetClassName()))},
                    {"shown", tlw->IsShown()},
                    {"active", tlw->IsActive()},
                    {"maximized", tlw->IsMaximized()},
                    {"iconized", tlw->IsIconized()},
                    {"modal", dlg != nullptr && dlg->IsModal()},
                    {"rect", {{"x", rc.x}, {"y", rc.y}, {"width", rc.width}, {"height", rc.height}}},
                });
            }
            out = json{{"count", windows.size()}, {"windows", std::move(windows)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(win_list_cmd));

    Automation::NativeCommand win_set_cmd;
    win_set_cmd.key         = "window_set";
    win_set_cmd.title       = "Control window geometry and state";
    win_set_cmd.group       = "View";
    win_set_cmd.description = "Raise, maximize, minimize, restore, resize, or reposition the main window or a titled top-level window.";
    win_set_cmd.listed      = true;
    win_set_cmd.guard       = Automation::CommandGuard::Mutate;
    win_set_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"title", {{"type", "string"}, {"description", "Optional case-insensitive title substring. Defaults to main window."}}},
             {"action",
              {{"type", "string"},
               {"enum", json::array({"raise", "maximize", "minimize", "restore"})},
               {"description", "Window state action."}}},
             {"size", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 100}}}, {"minItems", 2}, {"maxItems", 2}, {"description", "[width, height] in pixels."}}},
             {"position", {{"type", "array"}, {"items", {{"type", "integer"}}}, {"minItems", 2}, {"maxItems", 2}, {"description", "[x, y] screen coordinates."}}},
         }},
    };
    win_set_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string title = args.value("title", std::string{});
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            wxTopLevelWindow* tlw = find_target_tlw(title);
            if (tlw == nullptr)
                throw Automation::ToolFailure("Target window not found", {{"code", "window_not_found"}});

            if (args.contains("action") && args["action"].is_string()) {
                const std::string act = args["action"].get<std::string>();
                if (act == "raise") {
                    if (tlw->IsIconized())
                        tlw->Iconize(false);
                    tlw->Show(true);
                    tlw->Raise();
                } else if (act == "maximize") {
                    tlw->Maximize(true);
                } else if (act == "minimize") {
                    tlw->Iconize(true);
                } else if (act == "restore") {
                    tlw->Iconize(false);
                    tlw->Maximize(false);
                }
            }
            if (args.contains("size") && args["size"].is_array() && args["size"].size() == 2) {
                tlw->SetSize(args["size"][0].get<int>(), args["size"][1].get<int>());
            }
            if (args.contains("position") && args["position"].is_array() && args["position"].size() == 2) {
                tlw->SetPosition(wxPoint(args["position"][0].get<int>(), args["position"][1].get<int>()));
            }

            const wxRect rc = tlw->GetScreenRect();
            out             = json{
                {"title", into_u8(tlw->GetTitle())},
                {"maximized", tlw->IsMaximized()},
                {"iconized", tlw->IsIconized()},
                {"rect", {{"x", rc.x}, {"y", rc.y}, {"width", rc.width}, {"height", rc.height}}},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(win_set_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
