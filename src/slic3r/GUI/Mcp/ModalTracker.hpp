#pragma once

#include <nlohmann/json.hpp>

#include <wx/modalhook.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

class wxDialog;
class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

// How press_dialog_button() answered the dialog.
enum class DialogPress {
    Pressed, // clicked/fired a shown button so its handler runs
    Ended,   // ended a wx dialog directly via EndModal(id)
    Disabled,
    Hidden,
    Failed,
};

// A pre-registered answer for modal dialogs whose title or message matches `pattern`.
struct AutoAnswerRule
{
    std::string pattern; // ECMAScript regex, case-insensitive
    std::string button;  // yes|no|ok|cancel|close|apply|<button label>|<numeric id>
    std::regex  compiled;
    int         uses = 0;
    std::string path;
    bool        overwrite = false;
};

AutoAnswerRule make_rule(const std::string& pattern, const std::string& button, const std::string& path = {}, bool overwrite = false);
bool           rule_matches(const AutoAnswerRule& rule, const std::string& title, const std::string& message, const std::string& text);

bool                       is_native_dialog(wxDialog* dialog);
nlohmann::json             message_box_buttons(wxDialog* dialog);
nlohmann::json             describe_dialog(wxDialog* dialog, std::string* text = nullptr);
int                        dialog_button_by_label(wxDialog* dialog, const std::string& label);
int                        standard_dialog_button(const std::string& button);
int                        resolve_dialog_button(wxDialog* dialog, const std::string& button);
bool                       has_dialog_button(wxDialog* dialog, int id);
std::optional<DialogPress> refused_press(wxDialog* dialog, int id);
DialogPress                press_dialog_button(wxDialog* dialog, int id);

class ModalTracker final : public wxModalDialogHook
{
public:
    ModalTracker();
    ~ModalTracker() override;

    ModalTracker(const ModalTracker&)            = delete;
    ModalTracker& operator=(const ModalTracker&) = delete;

    // UI thread only.
    const std::vector<wxDialog*>& stack() const { return m_stack; }
    wxDialog*                     top() const { return m_stack.empty() ? nullptr : m_stack.back(); }
    std::uint64_t                 serial(const wxDialog* dialog) const;
    bool                          is_open(std::uint64_t serial) const;

    // Layered auto-answer rules (thread-safe).
    int            push_rules(std::vector<AutoAnswerRule> rules, bool paused = false);
    void           pop_rules(int layer);
    void           set_paused(int layer, bool paused);
    nlohmann::json rules_json() const;
    bool           rule_in_force(int layer, const std::string& pattern, const std::string& button) const;
    void           count_use(int layer, const std::string& pattern, const std::string& button, const std::string& title,
                             const std::string& message);

    using RuleAnswered = std::function<void(int layer, const std::string& title, const std::string& message, const std::string& pattern,
                                            const std::string& button)>;
    void set_on_answered(RuleAnswered fn) { m_on_answered = std::move(fn); }

    // [{title, message, class, native, buttons:[{id, label, enabled?}]}] of open modals.
    nlohmann::json snapshot();
    bool           any_open() const;
    bool           empty() const { return !any_open(); }

protected:
    int  Enter(wxDialog* dialog) override;
    void Exit(wxDialog* dialog) override;

private:
    void push(wxDialog* dialog);
    void publish();

    std::vector<wxDialog*>     m_stack;
    std::vector<std::uint64_t> m_serials;
    std::uint64_t              m_last_serial = 0;

    mutable std::mutex                                   m_mutex;
    nlohmann::json                                       m_snapshot = nlohmann::json::array();
    std::vector<std::pair<int, std::vector<AutoAnswerRule>>> m_layers;
    std::set<int>                                        m_paused_layers;
    int                                                  m_next_layer = 1;
    RuleAnswered                                         m_on_answered;
};

}}} // namespace Slic3r::GUI::Mcp
