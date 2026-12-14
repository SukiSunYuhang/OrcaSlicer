#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>
#include <wx/dialog.h>
#include <wx/event.h>
#include <wx/glcanvas.h>
#include <wx/menu.h>
#include <wx/webview.h>
#include <wx/window.h>
#if wxUSE_UIACTIONSIMULATOR
#include <wx/uiaction.h>
#endif

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::string lower_ascii_gui(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

wxWindow* resolve_target_root(const std::string& target)
{
    if (target == "dialog") {
        if (AutomationRuntime* rt = wxGetApp().automation_runtime()) {
            if (wxDialog* top = rt->modals().top())
                return top;
        }
        return nullptr;
    }
    return wxGetApp().mainframe;
}

int parse_key_code(const std::string& key_str)
{
    const std::string low = lower_ascii_gui(key_str);
    if (low == "enter" || low == "return") return WXK_RETURN;
    if (low == "esc" || low == "escape") return WXK_ESCAPE;
    if (low == "tab") return WXK_TAB;
    if (low == "space") return WXK_SPACE;
    if (low == "backspace") return WXK_BACK;
    if (low == "delete" || low == "del") return WXK_DELETE;
    if (low == "up") return WXK_UP;
    if (low == "down") return WXK_DOWN;
    if (low == "left") return WXK_LEFT;
    if (low == "right") return WXK_RIGHT;
    if (low == "home") return WXK_HOME;
    if (low == "end") return WXK_END;
    if (low == "pageup") return WXK_PAGEUP;
    if (low == "pagedown") return WXK_PAGEDOWN;
    if (low.size() == 2 && low[0] == 'f' && std::isdigit(static_cast<unsigned char>(low[1])))
        return WXK_F1 + (low[1] - '1');
    if (low == "f10") return WXK_F10;
    if (low == "f11") return WXK_F11;
    if (low == "f12") return WXK_F12;
    if (key_str.size() == 1)
        return static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(key_str[0])));
    return WXK_NONE;
}

} // namespace

void register_gui_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand list_cmd;
    list_cmd.key         = "widget_list";
    list_cmd.title       = "Inspect GUI widget tree";
    list_cmd.group       = "GUI";
    list_cmd.description = "Traverse active main window or topmost modal dialog hierarchy (wx widgets, menus, toolbars, gizmos, object_list, plates, webviews) and return locators, labels, values, and rects.";
    list_cmd.listed      = true;
    list_cmd.read_only   = true;
    list_cmd.idempotent  = true;
    list_cmd.guard       = Automation::CommandGuard::Recover;
    list_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"window", {{"type", "string"}, {"enum", json::array({"main", "dialog"})}, {"description", "Target root: 'main' or 'dialog'. Default 'main'."}}},
             {"target",
              {{"type", "string"},
               {"enum", json::array({"wx", "all", "menu", "toolbar", "gizmo", "object_list", "plate", "webview"})},
               {"description", "Target domain to inspect. Default 'wx'."}}},
             {"query", {{"type", "string"}, {"description", "Optional case-insensitive substring matched against locator, label, name, path, or value."}}},
             {"include_hidden", {{"type", "boolean"}, {"description", "Include hidden widgets/webviews. Default false."}}},
             {"max_nodes", {{"type", "integer"}, {"minimum", 1}, {"maximum", 500}, {"description", "Max returned nodes. Default 150."}}},
         }},
    };
    list_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string window_target  = args.value("window", std::string{"main"});
        const std::string domain_target  = args.value("target", std::string{"wx"});
        const std::string query          = args.value("query", std::string{});
        const bool        include_hidden = args.value("include_hidden", false);
        const std::size_t max_nodes      = args.value("max_nodes", std::size_t{150});

        json out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxWindow* root = resolve_target_root(window_target);
            if (root == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not available", {{"code", "window_not_found"}});
            json nodes = inspect_ui_targets(root, domain_target, query, include_hidden, max_nodes);
            out        = json{{"window", window_target}, {"target", domain_target}, {"count", nodes.size()}, {"nodes", std::move(nodes)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(list_cmd));

    Automation::NativeCommand click_cmd;
    click_cmd.key         = "widget_click";
    click_cmd.title       = "Click a GUI widget";
    click_cmd.group       = "GUI";
    click_cmd.description = "Click a visible, enabled button, checkbox, radio, or toggle button identified by locator or label.";
    click_cmd.listed      = true;
    click_cmd.guard       = Automation::CommandGuard::Recover;
    click_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"locator", {{"type", "string"}, {"description", "Exact widget locator path returned by widget_list."}}},
             {"label", {{"type", "string"}, {"description", "Label or name match when locator is not supplied."}}},
             {"window", {{"type", "string"}, {"enum", json::array({"main", "dialog"})}, {"description", "Target root: 'main' or 'dialog'. Default 'main'."}}},
         }},
    };
    click_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string locator = args.value("locator", std::string{});
        const std::string label   = args.value("label", std::string{});
        const std::string target  = args.value("window", std::string{"main"});
        if (locator.empty() && label.empty())
            return Automation::ToolResult::error("Provide 'locator' or 'label'", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxWindow* root = resolve_target_root(target);
            if (root == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not available", {{"code", "window_not_found"}});
            const WidgetMatch match = find_widget(root, locator, label);
            if (match.window == nullptr)
                throw Automation::ToolFailure("No matching widget found", {{"code", "widget_not_found"}});
            std::string err;
            if (!trigger_widget_click(match.window, err))
                throw Automation::ToolFailure(err, {{"code", "click_failed"}, {"locator", match.locator}});
            out = json{{"clicked", true}, {"locator", match.locator}, {"class", match.cls}, {"label", match.label}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(click_cmd));

    Automation::NativeCommand set_val_cmd;
    set_val_cmd.key         = "widget_set_value";
    set_val_cmd.title       = "Set a GUI widget value";
    set_val_cmd.group       = "GUI";
    set_val_cmd.description = "Set the value of a text, checkbox, choice, combobox, spin, or slider widget identified by locator or label.";
    set_val_cmd.listed      = true;
    set_val_cmd.guard       = Automation::CommandGuard::Recover;
    set_val_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"value"})},
        {"properties",
         {
             {"locator", {{"type", "string"}, {"description", "Exact widget locator path from widget_list."}}},
             {"label", {{"type", "string"}, {"description", "Label/name match if locator is omitted."}}},
             {"value", {{"description", "New value (string, number, or boolean depending on control type)."}}},
             {"window", {{"type", "string"}, {"enum", json::array({"main", "dialog"})}, {"description", "Target root: 'main' or 'dialog'. Default 'main'."}}},
         }},
    };
    set_val_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string locator = args.value("locator", std::string{});
        const std::string label   = args.value("label", std::string{});
        const std::string target  = args.value("window", std::string{"main"});
        if (locator.empty() && label.empty())
            return Automation::ToolResult::error("Provide 'locator' or 'label'", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxWindow* root = resolve_target_root(target);
            if (root == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not available", {{"code", "window_not_found"}});
            const WidgetMatch match = find_widget(root, locator, label);
            if (match.window == nullptr)
                throw Automation::ToolFailure("No matching widget found", {{"code", "widget_not_found"}});
            std::string applied;
            std::string err;
            if (!apply_widget_value(match.window, args.at("value"), applied, err))
                throw Automation::ToolFailure(err, {{"code", "set_value_failed"}, {"locator", match.locator}});
            out = json{{"updated", true}, {"locator", match.locator}, {"class", match.cls}, {"value", applied}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(set_val_cmd));

    Automation::NativeCommand key_cmd;
    key_cmd.key         = "keyboard_press";
    key_cmd.title       = "Send a keyboard shortcut or key press";
    key_cmd.group       = "GUI";
    key_cmd.description = "Dispatch a key press with optional modifiers (ctrl, shift, alt) to the active focused window.";
    key_cmd.listed      = true;
    key_cmd.guard       = Automation::CommandGuard::Recover;
    key_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"key"})},
        {"properties",
         {
             {"key", {{"type", "string"}, {"minLength", 1}, {"description", "Key name (e.g. 'enter', 'escape', 'tab', 'space', 'f1', 'a', 'z')."}}},
             {"modifiers",
              {{"type", "array"},
               {"items", {{"type", "string"}, {"enum", json::array({"ctrl", "shift", "alt"})}}},
               {"description", "Optional modifier keys."}}},
             {"window", {{"type", "string"}, {"enum", json::array({"main", "dialog"})}, {"description", "Target root. Default 'main'."}}},
         }},
    };
    key_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string key_str = args.at("key").get<std::string>();
        const int         keycode = parse_key_code(key_str);
        if (keycode == WXK_NONE)
            return Automation::ToolResult::error("Unsupported key name: " + key_str, {{"code", "invalid_arguments"}});

        int mods = wxMOD_NONE;
        if (args.contains("modifiers") && args["modifiers"].is_array()) {
            for (const auto& m : args["modifiers"]) {
                const std::string s = m.get<std::string>();
                if (s == "ctrl") mods |= wxMOD_CONTROL;
                else if (s == "shift") mods |= wxMOD_SHIFT;
                else if (s == "alt") mods |= wxMOD_ALT;
            }
        }
        const std::string target = args.value("window", std::string{"main"});

        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxWindow* root = resolve_target_root(target);
            if (root == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not available", {{"code", "window_not_found"}});
            root->Raise();
            wxWindow* dest = wxWindow::FindFocus();
            if (dest == nullptr)
                dest = root;

#if wxUSE_UIACTIONSIMULATOR
            wxUIActionSimulator sim;
            if (!sim.Char(keycode, mods)) {
                wxKeyEvent down(wxEVT_KEY_DOWN);
                down.m_keyCode = keycode;
                down.SetEventObject(dest);
                dest->GetEventHandler()->ProcessEvent(down);
                wxKeyEvent up(wxEVT_KEY_UP);
                up.m_keyCode = keycode;
                up.SetEventObject(dest);
                dest->GetEventHandler()->ProcessEvent(up);
            }
#else
            wxKeyEvent down(wxEVT_KEY_DOWN);
            down.m_keyCode = keycode;
            down.SetEventObject(dest);
            dest->GetEventHandler()->ProcessEvent(down);
            wxKeyEvent up(wxEVT_KEY_UP);
            up.m_keyCode = keycode;
            up.SetEventObject(dest);
            dest->GetEventHandler()->ProcessEvent(up);
#endif
        });

        return Automation::ToolResult::ok({{"sent", true}, {"key", key_str}, {"keycode", keycode}, {"modifiers", mods}});
    };
    catalog.add(std::move(key_cmd));

    Automation::NativeCommand mouse_cmd;
    mouse_cmd.key         = "mouse_gesture";
    mouse_cmd.title       = "Dispatch mouse gesture on 3D canvas or widget";
    mouse_cmd.group       = "GUI";
    mouse_cmd.description = "Simulate click, double_click, move, down, up, drag (with optional waypoints), or wheel gesture on the 3D canvas or a named GUI widget.";
    mouse_cmd.listed      = true;
    mouse_cmd.guard       = Automation::CommandGuard::Recover;
    mouse_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"action",
              {{"type", "string"},
               {"enum", json::array({"click", "double_click", "move", "down", "up", "drag", "wheel"})},
               {"description", "Gesture type. Default 'click'."}}},
             {"target",
              {{"type", "string"},
               {"enum", json::array({"canvas", "preview", "widget"})},
               {"description", "Target surface: active 3D canvas, Preview canvas, or named widget. Default 'canvas'."}}},
             {"locator", {{"type", "string"}, {"description", "Widget locator when target='widget'."}}},
             {"label", {{"type", "string"}, {"description", "Widget label when target='widget'."}}},
             {"x", {{"type", "integer"}, {"description", "Start X coordinate in client pixels (default center)."}}},
             {"y", {{"type", "integer"}, {"description", "Start Y coordinate in client pixels (default center)."}}},
             {"to_x", {{"type", "integer"}, {"description", "Destination X coordinate for drag."}}},
             {"to_y", {{"type", "integer"}, {"description", "Destination Y coordinate for drag."}}},
             {"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 200}, {"description", "Interpolation steps for drag. Default 10."}}},
             {"button", {{"type", "string"}, {"enum", json::array({"left", "right", "middle"})}, {"description", "Mouse button. Default 'left'."}}},
             {"delta", {{"type", "integer"}, {"description", "Wheel notches/delta for action='wheel' (default 1)."}}},
             {"modifiers", {{"type", "array"}, {"items", {{"type", "string"}, {"enum", json::array({"ctrl", "shift", "alt"})}}}}},
         }},
    };
    mouse_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string action = args.value("action", std::string{"click"});
        const std::string target = args.value("target", std::string{"canvas"});
        const std::string button = args.value("button", std::string{"left"});
        const int         steps  = std::clamp(args.value("steps", 10), 1, 200);
        const int         delta  = args.value("delta", 1);

        bool mod_ctrl = false, mod_shift = false, mod_alt = false;
        if (args.contains("modifiers") && args["modifiers"].is_array()) {
            for (const auto& m : args["modifiers"]) {
                const std::string s = m.get<std::string>();
                if (s == "ctrl") mod_ctrl = true;
                else if (s == "shift") mod_shift = true;
                else if (s == "alt") mod_alt = true;
            }
        }

        int events_sent = 0;
        int start_x = 0, start_y = 0, end_x = 0, end_y = 0;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxWindow* dest = nullptr;
            if (target == "widget") {
                wxWindow* root = wxGetApp().mainframe;
                if (AutomationRuntime* rt = wxGetApp().automation_runtime()) {
                    if (wxDialog* top = rt->modals().top())
                        root = top;
                }
                const WidgetMatch m = find_widget(root, args.value("locator", std::string{}), args.value("label", std::string{}));
                dest                = m.window;
            } else {
                Plater* plater = wxGetApp().plater();
                if (plater != nullptr) {
                    GLCanvas3D* c = (target == "preview") ? plater->get_preview_canvas3D() : plater->get_current_canvas3D();
                    if (c != nullptr)
                        dest = c->get_wxglcanvas();
                }
            }
            if (dest == nullptr)
                throw Automation::ToolFailure("Target mouse surface is not available", {{"code", "target_not_found"}});

            const wxSize sz = dest->GetClientSize();
            start_x = args.value("x", std::max(0, sz.x / 2));
            start_y = args.value("y", std::max(0, sz.y / 2));
            end_x   = args.value("to_x", start_x);
            end_y   = args.value("to_y", start_y);

            const auto apply_mods = [&](wxMouseEvent& ev) {
                ev.SetControlDown(mod_ctrl);
                ev.SetShiftDown(mod_shift);
                ev.SetAltDown(mod_alt);
                ev.SetEventObject(dest);
            };
            const auto send_mouse = [&](wxEventType et, int px, int py, bool left_down = false, bool right_down = false,
                                        bool mid_down = false, int wheel_delta = 0) {
                wxMouseEvent ev(et);
                ev.SetPosition(wxPoint(px, py));
                ev.SetLeftDown(left_down);
                ev.SetRightDown(right_down);
                ev.SetMiddleDown(mid_down);
                if (wheel_delta != 0) {
                    ev.m_wheelRotation = wheel_delta;
                    ev.m_wheelDelta    = 120;
                }
                apply_mods(ev);
                dest->GetEventHandler()->ProcessEvent(ev);
                ++events_sent;
            };

            const wxEventType down_ev = (button == "right") ? wxEVT_RIGHT_DOWN
                                      : (button == "middle") ? wxEVT_MIDDLE_DOWN
                                                             : wxEVT_LEFT_DOWN;
            const wxEventType up_ev   = (button == "right") ? wxEVT_RIGHT_UP
                                      : (button == "middle") ? wxEVT_MIDDLE_UP
                                                             : wxEVT_LEFT_UP;
            const wxEventType dclk_ev = (button == "right") ? wxEVT_RIGHT_DCLICK
                                      : (button == "middle") ? wxEVT_MIDDLE_DCLICK
                                                             : wxEVT_LEFT_DCLICK;
            const bool is_l = (button == "left");
            const bool is_r = (button == "right");
            const bool is_m = (button == "middle");

            if (action == "move") {
                send_mouse(wxEVT_MOTION, start_x, start_y);
            } else if (action == "down") {
                send_mouse(down_ev, start_x, start_y, is_l, is_r, is_m);
            } else if (action == "up") {
                send_mouse(up_ev, start_x, start_y);
            } else if (action == "click") {
                send_mouse(wxEVT_MOTION, start_x, start_y);
                send_mouse(down_ev, start_x, start_y, is_l, is_r, is_m);
                send_mouse(up_ev, start_x, start_y);
            } else if (action == "double_click") {
                send_mouse(wxEVT_MOTION, start_x, start_y);
                send_mouse(dclk_ev, start_x, start_y, is_l, is_r, is_m);
                send_mouse(up_ev, start_x, start_y);
            } else if (action == "drag") {
                send_mouse(wxEVT_MOTION, start_x, start_y);
                send_mouse(down_ev, start_x, start_y, is_l, is_r, is_m);
                for (int i = 1; i <= steps; ++i) {
                    const int ix = start_x + ((end_x - start_x) * i) / steps;
                    const int iy = start_y + ((end_y - start_y) * i) / steps;
                    send_mouse(wxEVT_MOTION, ix, iy, is_l, is_r, is_m);
                }
                send_mouse(up_ev, end_x, end_y);
            } else if (action == "wheel") {
                const int raw_delta = (std::abs(delta) >= 120) ? delta : (delta * 120);
                send_mouse(wxEVT_MOUSEWHEEL, start_x, start_y, false, false, false, raw_delta);
            }
        });
        return Automation::ToolResult::ok({
            {"dispatched", true},
            {"action", action},
            {"target", target},
            {"events_sent", events_sent},
            {"start", json::array({start_x, start_y})},
            {"end", json::array({end_x, end_y})},
        });
    };
    catalog.add(std::move(mouse_cmd));

    Automation::NativeCommand menu_cmd;
    menu_cmd.key         = "menu_invoke";
    menu_cmd.title       = "Invoke a menu bar item";
    menu_cmd.group       = "GUI";
    menu_cmd.description = "Trigger an enabled main menu bar command by menu path/label (e.g. 'File > New Project') or numeric menu ID.";
    menu_cmd.listed      = true;
    menu_cmd.guard       = Automation::CommandGuard::Recover;
    menu_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Menu item path ('Menu > Item' or 'Menu/Item') or item label."}}},
             {"id", {{"type", "integer"}, {"description", "Numeric wxMenuItem ID."}}},
         }},
    };
    menu_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string        path_query = args.value("path", std::string{});
        const std::optional<int> item_id    = args.contains("id") ? std::optional<int>(args["id"].get<int>()) : std::nullopt;
        if (path_query.empty() && !item_id.has_value())
            return Automation::ToolResult::error("Provide 'path' or 'id'", {{"code", "invalid_arguments"}});

        json out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            MainFrame* frame = wxGetApp().mainframe;
            if (frame == nullptr || frame->GetMenuBar() == nullptr)
                throw Automation::ToolFailure("Main menu bar is not available", {{"code", "no_menubar"}});
            std::string matched_path;
            wxMenuItem* item = find_menubar_item(frame->GetMenuBar(), path_query, item_id, matched_path);
            if (item == nullptr)
                throw Automation::ToolFailure("Menu item not found", {{"code", "menu_item_not_found"}});
            if (!item->IsEnabled())
                throw Automation::ToolFailure("Menu item is disabled: " + matched_path, {{"code", "menu_item_disabled"}});

            wxCommandEvent ev(wxEVT_MENU, item->GetId());
            ev.SetEventObject(frame);
            if (item->IsCheckable()) {
                const bool next = !item->IsChecked();
                item->Check(next);
                ev.SetInt(next ? 1 : 0);
            }
            const bool handled = frame->GetEventHandler()->ProcessEvent(ev);
            out = json{
                {"invoked", true},
                {"handled", handled},
                {"id", item->GetId()},
                {"path", matched_path},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(menu_cmd));

    Automation::NativeCommand web_list_cmd;
    web_list_cmd.key         = "webview_list";
    web_list_cmd.title       = "List active WebView controls";
    web_list_cmd.group       = "GUI";
    web_list_cmd.description = "Enumerate live wxWebView instances across the main window and open dialogs with index, title, url, shown, and rect.";
    web_list_cmd.listed      = true;
    web_list_cmd.read_only   = true;
    web_list_cmd.idempotent  = true;
    web_list_cmd.guard       = Automation::CommandGuard::Recover;
    web_list_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"include_hidden", {{"type", "boolean"}, {"description", "Include hidden WebViews. Default true."}}}}},
    };
    web_list_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const bool include_hidden = args.value("include_hidden", true);
        json       out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            const auto items = enumerate_webviews(nullptr, include_hidden);
            json       arr   = json::array();
            for (const auto& wv : items) {
                arr.push_back(json{
                    {"index", wv.index},
                    {"id", wv.id},
                    {"name", wv.name},
                    {"title", wv.title},
                    {"url", wv.url},
                    {"shown", wv.shown},
                    {"rect", {{"x", wv.x}, {"y", wv.y}, {"width", wv.width}, {"height", wv.height}}},
                });
            }
            out = json{{"count", arr.size()}, {"webviews", std::move(arr)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(web_list_cmd));

    Automation::NativeCommand web_eval_cmd;
    web_eval_cmd.key         = "webview_run_javascript";
    web_eval_cmd.title       = "Run JavaScript inside a WebView";
    web_eval_cmd.group       = "GUI";
    web_eval_cmd.description = "Evaluate JavaScript inside an embedded wxWebView selected by index, name, or url_contains (default: first shown WebView).";
    web_eval_cmd.listed      = true;
    web_eval_cmd.guard       = Automation::CommandGuard::Recover;
    web_eval_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"code"})},
        {"properties",
         {
             {"code", {{"type", "string"}, {"minLength", 1}, {"description", "JavaScript code string to evaluate."}}},
             {"index", {{"type", "integer"}, {"minimum", 0}, {"description", "0-based WebView index from webview_list."}}},
             {"name", {{"type", "string"}, {"description", "Exact wxWebView window name."}}},
             {"url_contains", {{"type", "string"}, {"description", "Substring matched against current WebView URL."}}},
         }},
    };
    web_eval_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string code         = args.at("code").get<std::string>();
        const std::string name_filter  = args.value("name", std::string{});
        const std::string url_filter   = args.value("url_contains", std::string{});
        const bool        has_idx      = args.contains("index");
        const std::size_t req_idx      = has_idx ? args["index"].get<std::size_t>() : 0;

        json out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            const auto views = enumerate_webviews(nullptr, /*include_hidden=*/true);
            const WebViewEntry* chosen = nullptr;
            for (const auto& wv : views) {
                if (has_idx && wv.index != req_idx)
                    continue;
                if (!name_filter.empty() && wv.name != name_filter)
                    continue;
                if (!url_filter.empty() && lower_ascii_gui(wv.url).find(lower_ascii_gui(url_filter)) == std::string::npos)
                    continue;
                if (!has_idx && name_filter.empty() && url_filter.empty() && !wv.shown)
                    continue;
                chosen = &wv;
                break;
            }
            if (chosen == nullptr && !has_idx && name_filter.empty() && url_filter.empty() && !views.empty())
                chosen = &views.front();
            if (chosen == nullptr || chosen->view == nullptr)
                throw Automation::ToolFailure("No matching wxWebView found", {{"code", "webview_not_found"}});

            wxString   js_out;
            const bool ok      = chosen->view->RunScript(from_u8(code), &js_out);
            const std::string raw = into_u8(js_out);
            json parsed = raw;
            if (!raw.empty()) {
                try {
                    parsed = json::parse(raw);
                } catch (...) {
                    parsed = raw;
                }
            }
            out = json{
                {"ok", ok},
                {"index", chosen->index},
                {"url", chosen->url},
                {"title", chosen->title},
                {"result", std::move(parsed)},
                {"raw_result", raw},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(web_eval_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
