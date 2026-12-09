#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"

#include <nlohmann/json.hpp>
#include <wx/dialog.h>
#include <wx/event.h>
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
    list_cmd.description = "Traverse active main window or topmost modal dialog widget hierarchy and return locators, labels, values, and screen rects.";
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
             {"query", {{"type", "string"}, {"description", "Optional case-insensitive substring matched against locator, label, name, or value."}}},
             {"include_hidden", {{"type", "boolean"}, {"description", "Include hidden widgets. Default false."}}},
             {"max_nodes", {{"type", "integer"}, {"minimum", 1}, {"maximum", 500}, {"description", "Max returned nodes. Default 150."}}},
         }},
    };
    list_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string target         = args.value("window", std::string{"main"});
        const std::string query          = args.value("query", std::string{});
        const bool        include_hidden = args.value("include_hidden", false);
        const std::size_t max_nodes      = args.value("max_nodes", std::size_t{150});

        json out;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxWindow* root = resolve_target_root(target);
            if (root == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not available", {{"code", "window_not_found"}});
            json nodes = inspect_widget_tree(root, query, include_hidden, max_nodes);
            out        = json{{"window", target}, {"count", nodes.size()}, {"nodes", std::move(nodes)}};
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
}

}}} // namespace Slic3r::GUI::Mcp
