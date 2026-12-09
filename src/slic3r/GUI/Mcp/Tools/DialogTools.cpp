#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"

#include <nlohmann/json.hpp>

#include <wx/dialog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using Slic3r::Automation::ToolFailure;
using nlohmann::json;

namespace {

std::string lower_ascii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::string refused_button_message(const std::string& button, DialogPress reason)
{
    if (reason == DialogPress::Disabled)
        return "Button \"" + button + "\" is disabled";
    return "Button \"" + button + "\" is on a hidden dialog page";
}

json current_dialogs(Automation::ToolContext& ctx, AutomationRuntime& runtime)
{
    json dialogs = json::array();
    ctx.run_ui(Automation::CommandGuard::Recover, [&] { dialogs = runtime.modals().snapshot(); });
    return dialogs;
}

bool wait_for_dialog_close(Automation::ToolContext& ctx, AutomationRuntime& runtime, std::uint64_t serial, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    for (;;) {
        bool still_open = false;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] { still_open = runtime.modals().is_open(serial); });
        if (!still_open)
            return true;
        if (std::chrono::steady_clock::now() >= deadline || ctx.cancelled())
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

wxDialog* find_target_dialog(ModalTracker& modals, const std::string& title_filter)
{
    const auto& stack = modals.stack();
    if (stack.empty()) {
        throw ToolFailure("No modal dialog is open", {{"code", "no_dialog"}, {"dialogs", modals.snapshot()}});
    }
    wxDialog* dialog = stack.back();
    if (!title_filter.empty()) {
        const std::string want = lower_ascii(title_filter);
        auto              contains = [&](wxDialog* d) {
            return lower_ascii(into_u8(d->GetTitle())).find(want) != std::string::npos;
        };
        if (!contains(dialog)) {
            for (wxDialog* d : stack) {
                if (contains(d)) {
                    throw ToolFailure("\"" + into_u8(d->GetTitle()) + "\" is under \"" + into_u8(dialog->GetTitle()) +
                                      "\"; answer the topmost dialog first");
                }
            }
            throw ToolFailure("No open dialog's title contains \"" + title_filter + "\"", {{"dialogs", modals.snapshot()}});
        }
    }
    if (is_native_dialog(dialog) && message_box_buttons(dialog).empty()) {
        throw ToolFailure("This native dialog (file or folder picker) cannot be pressed directly; register dialog_auto_answer before opening it",
                          {{"dialog", describe_dialog(dialog)}});
    }
    return dialog;
}

} // namespace

void register_dialog_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand answer_cmd;
    answer_cmd.key         = "dialog_answer";
    answer_cmd.title       = "Answer a modal dialog";
    answer_cmd.group       = "Dialogs";
    answer_cmd.description = "Press a button of the topmost modal dialog: yes, no, ok, cancel, close, apply, a button's label, or a numeric id. "
                             "Optional dialog.title verifies the topmost dialog's title contains that text (case-insensitive).";
    answer_cmd.listed      = true;
    answer_cmd.guard       = Automation::CommandGuard::Recover;
    answer_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"button"})},
        {"properties",
         {
             {"button", {{"type", "string"}, {"minLength", 1}, {"description", "Button to press (yes, no, ok, cancel, close, apply, label, or numeric id)."}}},
             {"dialog",
              {{"type", "object"},
               {"additionalProperties", false},
               {"properties", {{"title", {{"type", "string"}, {"description", "Substring the dialog title must contain (case-insensitive)."}}}}},
               {"description", "Target dialog check; defaults to the topmost modal dialog."}}},
         }},
    };
    answer_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        AutomationRuntime* runtime = wxGetApp().automation_runtime();
        if (runtime == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");

        const std::string button = args.at("button").get<std::string>();
        const std::string title_filter =
            args.contains("dialog") && args["dialog"].is_object() ? args["dialog"].value("title", std::string{}) : std::string{};

        std::string   dialog_title;
        std::uint64_t serial = 0;
        int           id     = wxID_NONE;
        bool          native = false;
        DialogPress   press  = DialogPress::Pressed;

        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxDialog* dialog = find_target_dialog(runtime->modals(), title_filter);
            dialog_title     = into_u8(dialog->GetTitle());
            serial           = runtime->modals().serial(dialog);
            id               = resolve_dialog_button(dialog, button);
            native           = is_native_dialog(dialog);
            if (id == wxID_NONE || (native && !has_dialog_button(dialog, id)))
                throw ToolFailure("The dialog has no button \"" + button + "\"", {{"dialog", describe_dialog(dialog)}});
            if (const std::optional<DialogPress> refused = refused_press(dialog, id))
                throw ToolFailure(refused_button_message(button, *refused), {{"dialog", describe_dialog(dialog)}});
            press = press_dialog_button(dialog, id);
            if (press == DialogPress::Failed)
                throw ToolFailure("The native dialog window could not be pressed; inspect app_state dialogs again",
                                  {{"dialog", describe_dialog(dialog)}});
        });

        const bool wait_close = native || press == DialogPress::Ended || press == DialogPress::Pressed;
        const bool closed     = wait_for_dialog_close(ctx, *runtime, serial, wait_close ? std::chrono::seconds(3) : std::chrono::milliseconds(100));

        json out{
            {"dialog", dialog_title},
            {"button", button},
            {"id", id},
            {"pressed", press == DialogPress::Pressed},
            {"closed", closed},
            {"dialogs", current_dialogs(ctx, *runtime)},
        };
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(answer_cmd));

    Automation::NativeCommand auto_cmd;
    auto_cmd.key         = "dialog_auto_answer";
    auto_cmd.title       = "Answer modal dialogs automatically";
    auto_cmd.group       = "Dialogs";
    auto_cmd.description = "Register session rules that answer modal dialogs automatically when their title or text matches a regex "
                           "(case-insensitive). Pass an empty rules array to clear existing session rules.";
    auto_cmd.listed      = true;
    auto_cmd.guard       = Automation::CommandGuard::Recover;
    auto_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"rules"})},
        {"properties",
         {
             {"rules",
              {{"type", "array"},
               {"description", "Ordered auto-answer rules (first match wins); empty array clears session rules."},
               {"items",
                {{"type", "object"},
                 {"additionalProperties", false},
                 {"required", json::array({"match", "button"})},
                 {"properties",
                  {
                      {"match", {{"type", "string"}, {"minLength", 1}, {"description", "ECMAScript regex (case-insensitive) matched against dialog title and text."}}},
                      {"button", {{"type", "string"}, {"minLength", 1}, {"description", "Button label, standard name (yes/no/ok/cancel/close/apply), or numeric id."}}},
                      {"path", {{"type", "string"}, {"description", "Absolute path for file or folder pickers (requires button='ok')."}}},
                      {"overwrite", {{"type", "boolean"}, {"description", "Allow a save picker to return an existing file at path."}}},
                  }}}}}},
         }},
    };
    auto_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        AutomationRuntime* runtime = wxGetApp().automation_runtime();
        if (runtime == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");

        std::vector<AutoAnswerRule> rules;
        for (const json& r : args.at("rules")) {
            rules.push_back(make_rule(r.at("match").get<std::string>(), r.at("button").get<std::string>(), r.value("path", std::string{}),
                                      r.value("overwrite", false)));
        }

        const std::vector<AutoAnswerRule> registered = rules;
        const int                         layer      = runtime->set_session_auto_answer(std::move(rules));

        std::optional<std::uint64_t> closed_serial;
        json                         answered;
        ctx.run_ui(Automation::CommandGuard::Recover, [&] {
            wxDialog*  top    = runtime->modals().top();
            const bool native = top != nullptr && is_native_dialog(top);
            if (top == nullptr || (native && message_box_buttons(top).empty()))
                return;

            std::string text;
            const json  info    = describe_dialog(top, &text);
            const std::string t = info.value("title", std::string{});
            const std::string m = info.value("message", std::string{});
            for (const AutoAnswerRule& rule : registered) {
                if (!rule.path.empty() || !rule_matches(rule, t, m, text))
                    continue;
                if (!runtime->modals().rule_in_force(layer, rule.pattern, rule.button))
                    return;
                const int id = resolve_dialog_button(top, rule.button);
                if (id == wxID_NONE || (native && !has_dialog_button(top, id)))
                    continue;
                if (const std::optional<DialogPress> refused = refused_press(top, id)) {
                    answered = {{"dialog", t}, {"button", rule.button}, {*refused == DialogPress::Hidden ? "hidden" : "disabled", true}};
                    return;
                }
                const std::uint64_t serial = runtime->modals().serial(top);
                if (press_dialog_button(top, id) != DialogPress::Failed) {
                    runtime->modals().count_use(layer, rule.pattern, rule.button, t, m);
                    closed_serial = serial;
                    answered      = {{"dialog", t}, {"button", rule.button}};
                    return;
                }
            }
        });

        if (closed_serial.has_value()) {
            const bool closed = wait_for_dialog_close(ctx, *runtime, *closed_serial, std::chrono::seconds(3));
            answered["closed"] = closed;
        }

        json out{
            {"rules", runtime->modals().rules_json()},
            {"dialogs", current_dialogs(ctx, *runtime)},
        };
        if (!answered.is_null())
            out["answered"] = std::move(answered);
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(auto_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
