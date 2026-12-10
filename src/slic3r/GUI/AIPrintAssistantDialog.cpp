
#include "AIPrintAssistantDialog.hpp"
#include "AIModelTools.hpp"
#include "GLCanvas3D.hpp"
#include "Plater.hpp"
#include "libslic3r_automation/McpCore.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/NativeCommands.hpp"
#include "slic3r/GUI/Mcp/ScreenCapture.hpp"
#include "slic3r/GUI/Operations/AiPreviewOps.hpp"

#include <thread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <wx/base64.h>
#include <wx/button.h>
#include <wx/choice.h>
#include <wx/collpane.h>
#include <wx/dialog.h>
#include <wx/file.h>
#include <wx/filedlg.h>
#include <wx/filename.h>
#include <wx/fontenum.h>
#include <wx/glcanvas.h>
#include <wx/image.h>
#include <wx/html/htmlwin.h>
#include <wx/html/htmlcell.h>
#include <wx/listbox.h>
#include <wx/mstream.h>
#include <wx/msgdlg.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/statline.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/timer.h>
#include <wx/weakref.h>
#include "libslic3r/ai_assistant/AIPrintAssistant.hpp"
#include "libslic3r/AppConfig.hpp"
#include "slic3r/Utils/AIOpenSCAD.hpp"
#include "slic3r/Utils/AIPrintAssistantChat.hpp"
#include "slic3r/Utils/AIPrintAssistantCredentials.hpp"
#include "slic3r/Utils/AIChatMarkdown.hpp"
#include "slic3r/Utils/Http.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Tab.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#ifdef _MSW_DARK_MODE
#include "dark_mode.hpp"
#endif

namespace Slic3r::GUI {
namespace {
namespace AI = AIPrintAssistant;
using json   = nlohmann::json;
wxString    from_utf8(const std::string& text) { return wxString::FromUTF8(text.data(), text.size()); }
std::string to_utf8(const wxString& text) { return std::string(text.ToUTF8().data()); }

wxColour assistant_color(const wxColour& light) { return StateColor::darkModeColorFor(light); }

Button* assistant_button(wxWindow* parent, const wxString& text, bool primary = false, const wxString& icon = {})
{
    auto* button = new Button(parent, text, icon, 0, 16);
    button->SetFont(Label::Body_13);
    button->SetPaddingSize(parent->FromDIP(wxSize(10, 5)));
    button->SetMinSize(parent->FromDIP(wxSize(28, 30)));
    button->SetCornerRadius(parent->FromDIP(5));
    button->SetBorderWidth(1);
    button->SetBackgroundColor(StateColor(std::make_pair(wxColour("#F0F0F1"), int(StateColor::Disabled)),
                                          std::make_pair(wxColour(primary ? "#26A69A" : "#F1F1F1"), int(StateColor::Hovered)),
                                          std::make_pair(wxColour(primary ? "#009688" : "#FFFFFF"), int(StateColor::Normal))));
    button->SetBorderColor(StateColor(std::make_pair(wxColour("#009688"), int(StateColor::Focused)),
                                      std::make_pair(wxColour(primary ? "#009688" : "#DBDBDB"), int(StateColor::Normal))));
    button->SetTextColor(StateColor(std::make_pair(wxColour("#6B6B6B"), int(StateColor::Disabled)),
                                    std::make_pair(wxColour(primary ? "#FEFEFE" : "#262E30"), int(StateColor::Normal))));
    return button;
}

Button* activity_button(wxWindow* parent, const wxString& text)
{
    auto* button = assistant_button(parent, text);
    button->SetCenter(false);
    button->SetFont(Label::Body_12);
    button->SetBorderColor(StateColor(std::make_pair(wxColour("#009688"), int(StateColor::Focused)),
                                      std::make_pair(wxColour("#FFFFFF"), int(StateColor::Normal))));
    button->SetTextColor(StateColor(wxColour("#6B6B6A")));
    return button;
}

wxString disclosure_label(const wxString& text, bool expanded) { return wxString(expanded ? L"\u25BE  " : L"\u25B8  ") + text; }

// The endpoint shown in settings. The company gateway also says where its keys come from.
wxString endpoint_label(AI::Provider provider)
{
    auto text = from_utf8(AI::provider_info(provider).endpoint);
    if (provider == AI::Provider::Gateway)
        text += "\n" + _L("Company network only. For a key, sign in at sso.s.com, open ai-gateway, subscribe to the basic plan and "
                          "create an API key.");
    return text;
}

// The fixed-width font for code and tables: Consolas where it is installed
// (Windows), otherwise the platform's own teletype face.
wxFont code_font()
{
    static const bool consolas = wxFontEnumerator::IsValidFacename("Consolas");
    auto              info     = wxFontInfo(Label::Body_14.GetPointSize()).Family(wxFONTFAMILY_TELETYPE);
    return wxFont(consolas ? info.FaceName("Consolas") : info);
}

// Edit scopes in the order of the scope combo box. Printer settings have no
// edit scope: the assistant never changes them.
wxString scope_label(AI::Scope scope)
{
    switch (scope) {
    case AI::Scope::Process: return _L("Global process");
    case AI::Scope::Filament: return _L("Global filament");
    default: return _L("Object");
    }
}

struct AiAssistantToolPolicy
{
    std::vector<std::string> allow_tools;
    std::set<std::string>    deny_tools;
    bool                     include_plugin_tools = false;
};

AiAssistantToolPolicy default_ai_tool_policy()
{
    AiAssistantToolPolicy policy;
    policy.allow_tools = {
        // Upstream Context / Settings / Slice / Knowledge / Preview status (8)
        "ai_context_snapshot",
        "settings_list",
        "settings_propose",
        "plate_slice",
        "slice_context_get",
        "gcode_read",
        "knowledge_search",
        "preview_status",
        // Upstream Feature Detection (1)
        "model_features_detect",
        // Upstream M01-M21 Modeling, Color Mixing & Native Handoff (19)
        "object_add_primitive",
        "object_transform",
        "object_clone",
        "object_delete",
        "object_rename",
        "object_split",
        "object_set_filament",
        "object_set_part_type",
        "object_text",
        "object_paint_surface",
        "object_boolean",
        "object_simplify",
        "object_cut",
        "object_add_feature_modifier",
        "object_set_modifier_settings",
        "filament_create_mix",
        "filament_match_color",
        "gizmo_open",
        "plater_native_action",
    };
    if (!AI::find_openscad().empty()) {
        policy.allow_tools.push_back("model_generate_openscad");
        policy.allow_tools.push_back("model_get_source");
    }
    policy.deny_tools = {
        "preview_apply",
        "preview_dismiss",
        "preview_revert",
        "undo",
        "redo",
        "tool_list",
        "tool_describe",
        "tool_call",
    };
    policy.include_plugin_tools = false;
    return policy;
}

static void prepare_image_attachment(const std::string& original, int thumb_w, int thumb_h, AI::ImageInput& out_input, wxBitmap& out_thumb);

constexpr const char* PROJECT_EDITED_EVENT =
    "[Application event] The project changed outside the assistant, so the live preview ended. Its changes and the user's edits are "
    "both kept and are now the starting point; Apply, Dismiss and Revert no longer cover them. Read fresh context before proposing "
    "more changes.";

struct RequestResult
{
    std::atomic<bool> cancelled{false};
    std::mutex        mutex;
    bool              done   = false;
    unsigned          status = 0;
    std::string       body, error, headers;
};

class AIPrintAssistantPanel final : public wxPanel
{
public:
    AIPrintAssistantPanel(wxWindow* parent, Plater* plater, std::function<void()> close);
    ~AIPrintAssistantPanel() override
    {
        if (m_plater)
            m_plater->ai_preview_session().set_listener({});
        cancel_request();
    }
    void update_theme();
    void suspend()
    {
        if (busy()) {
            cancel_request();
            add_message(_L("Stopped"), _L("The request was cancelled."));
        }
    }

private:
    Plater*                     m_plater;
    wxTimer                     m_timer;
    wxScrolledWindow*           m_body       = nullptr;
    wxBoxSizer*                 m_messages   = nullptr;
    ComboBox*                   m_scope      = nullptr;
    wxTextCtrl*                 m_prompt     = nullptr;
    Label*                      m_status     = nullptr;
    Label*                      m_connection = nullptr;
    Button *                    m_send = nullptr, *m_stop = nullptr, *m_settings = nullptr, *m_new = nullptr;
    Button *                    m_add_images = nullptr, *m_capture_view = nullptr, *m_remove_image = nullptr, *m_apply = nullptr, *m_revert = nullptr;
    Button *                    m_dismiss = nullptr;
    wxPanel*                    m_preview_bar   = nullptr;
    Label*                      m_preview_label = nullptr;
    wxPanel*                    m_welcome       = nullptr;
    StaticBox*                  m_composer      = nullptr;
    wxPanel*                    m_attachments   = nullptr;
    wxListBox*                  m_image_list    = nullptr;
    wxStaticBitmap*             m_image_preview = nullptr;
    std::vector<AI::ImageInput> m_images, m_turn_images;
    std::vector<wxBitmap>       m_thumbnails;
    AI::Provider                m_provider = AI::DEFAULT_PROVIDER;
    std::string                 m_key, m_model = AI::provider_info(AI::DEFAULT_PROVIDER).default_model;
    json                        m_history = json::array();
    struct TextBlock
    {
        wxHtmlWindow* label;
        wxString      text;
        wxString      rendered;
        int           width = -1;
    };
    std::vector<TextBlock> m_texts;
    wxHtmlWindow*          m_stream_text = nullptr;
    wxPanel*               m_stream_card = nullptr;
    struct Activity
    {
        wxPanel *panel = nullptr, *content = nullptr;
        Button*  toggle = nullptr;
        Label*   status = nullptr;
        wxString title;
        int      tools = 0, errors = 0;
        bool     has_updates = false;
    };
    std::shared_ptr<Activity>         m_activity;
    wxString                          m_tool_summary;
    std::shared_ptr<RequestResult>    m_result;
    Http::Ptr                         m_request;
    std::unique_ptr<AI::ChatStream>   m_stream;
    size_t                            m_consumed = 0;
    int                               m_rounds   = 0;
    std::chrono::steady_clock::time_point m_request_since;
    // A busy or dropped request is sent again after a pause, up to MAX_RETRIES times per round.
    int                                                  m_attempt = 0;
    std::optional<std::chrono::steady_clock::time_point> m_retry_at;
    wxString                                             m_retry_reason;
    // Tool calls of the current response, executed sequentially through McpCore::call.
    std::deque<AI::ChatToolCall> m_tool_queue;
    // A tool call paused on a question to the user (scope change, keep_default approval,
    // plugin confirmation, interactive gizmo, or destructive operation).
    struct Confirmation
    {
        AI::ChatToolCall call;
        // Carries out the user's choice and returns the tool result; note is shown on the card.
        std::function<json(bool accepted, wxString& note)> answer;
        json                                               stopped; // The result if the user stops the assistant instead.
        wxWeakRef<Button>                                  accept, decline;
        wxWeakRef<Label>                                   outcome;
    };
    std::optional<Confirmation> m_confirmation;
    struct McpToolCallState
    {
        std::atomic<bool>                    done{false};
        std::atomic<bool>                    cancelled{false};
        std::mutex                           job_mutex;
        std::string                          active_job_id;
        bool                                 is_error = false;
        std::string                          error_code;
        json                                 payload;
        std::vector<Automation::ImageContent> raw_images;
    };
    struct McpToolWait
    {
        AI::ChatToolCall                      call;
        AI::ExternalToolDef                   def;
        json                                  effective_args;
        std::shared_ptr<McpToolCallState>     state;
        std::chrono::steady_clock::time_point since;
    };
    std::optional<McpToolWait>        m_mcp_wait;
    std::vector<AI::ExternalToolDef>  m_mcp_tools;
    bool                              m_layout_pending = false;
    int                               m_body_width     = -1;
    struct ThemeBinding
    {
        wxWeakRef<wxWindow> window;
        wxColour            background, foreground;
    };
    std::vector<ThemeBinding> m_theme_bindings;

    void style_window(wxWindow* window, const wxColour& background = wxColour("#FFFFFF"), const wxColour& foreground = wxColour("#262E30"));
    Label*        add_label(wxWindow* parent, const wxString& text, const wxFont& font, bool muted = false);
    wxPanel*      add_card(const wxString& title, bool user = false);
    wxHtmlWindow* add_text(wxWindow* parent, const wxString& text);
    void          add_message(const wxString& title, const wxString& text);
    void          set_text(wxHtmlWindow* label, const wxString& text);
    void          layout_chat(bool scroll = true);
    void          begin_activity();
    void          update_activity(const wxString& status);
    void          refresh_activity(const std::shared_ptr<Activity>& activity);
    void          finish_activity(const wxString& status, bool hide_empty = false);
    void          render_stream();
    void          add_tool_card(const AI::ChatToolCall& call, const json& result, bool error);
    void          settings();
    void          new_chat();
    void          set_busy(bool busy);
    void          show_error(const std::exception& error);
    void          request_proposal();
    void          start_request(bool retry = false);
    void          poll_request();
    bool          schedule_retry(bool retryable, const std::string& headers, const wxString& reason);
    void          poll_retry();
    bool          busy() const
    {
        return m_result || m_confirmation || m_mcp_wait || m_retry_at;
    }
    void          run_tools();
    void          record_tool_result(const AI::ChatToolCall& call, json result, bool failed, const std::vector<AI::ImageInput>& images = {});
    void          ask(Confirmation                 confirmation,
                      const wxString&              title,
                      const std::vector<wxString>& texts,
                      const wxString&              accept,
                      const wxString&              decline,
                      const wxString&              status);
    void          answer_confirmation(bool accepted);
    void          refresh_mcp_tools();
    bool          dispatch_mcp_tool(const AI::ChatToolCall& call);
    void          launch_mcp_tool_worker(const AI::ChatToolCall& call, const AI::ExternalToolDef& def, const json& effective_args);
    void          poll_mcp_tool();
    void          abandon_tools();
    void          cancel_request(const wxString& status = _L("Stopped"));
    AI::Scope     selected_scope() const;
    Ops::AiPreviewSession& preview_session() const { return m_plater->ai_preview_session(); }
    void          on_preview_session_changed(bool externally_ended, bool was_pending, const std::string& changed_by);
    void          add_images();
    void          capture_3d_view();
    void          attach_image_bytes(const std::string& original, const wxString& label);
    void          remove_image();
    void          preview_image();
    void          end_preview_if_edited();
    void          update_preview();
    void          accept_preview();
    bool          restore_preview(bool notify = true);
};

void AIPrintAssistantPanel::style_window(wxWindow* window, const wxColour& background, const wxColour& foreground)
{
    m_theme_bindings.push_back({window, background, foreground});
    window->SetBackgroundColour(assistant_color(background));
    window->SetForegroundColour(assistant_color(foreground));
#ifdef _MSW_DARK_MODE
    if (dynamic_cast<wxScrollHelper*>(window) || dynamic_cast<wxTextCtrl*>(window) || dynamic_cast<wxListBox*>(window))
        NppDarkMode::SetDarkExplorerTheme(window->GetHWND());
#endif
}

Label* AIPrintAssistantPanel::add_label(wxWindow* parent, const wxString& text, const wxFont& font, bool muted)
{
    auto*      label      = new Label(parent, font, text);
    const auto background = parent->GetBackgroundColour();
    style_window(label, wxGetApp().dark_mode() ? StateColor::lightModeColorFor(background) : background,
                 wxColour(muted ? "#6B6B6A" : "#262E30"));
    return label;
}

void AIPrintAssistantPanel::update_theme()
{
    m_theme_bindings.erase(std::remove_if(m_theme_bindings.begin(), m_theme_bindings.end(),
                                          [](const ThemeBinding& item) { return !item.window; }),
                           m_theme_bindings.end());
    for (const auto& item : m_theme_bindings) {
        item.window->SetBackgroundColour(assistant_color(item.background));
        item.window->SetForegroundColour(assistant_color(item.foreground));
#ifdef _MSW_DARK_MODE
        if (dynamic_cast<wxScrollHelper*>(item.window.get()) || dynamic_cast<wxTextCtrl*>(item.window.get()) ||
            dynamic_cast<wxListBox*>(item.window.get()))
            NppDarkMode::SetDarkExplorerTheme(item.window->GetHWND());
#endif
        item.window->Refresh();
    }
    for (auto& block : m_texts)
        block.width = -1;
    layout_chat(false);
    Refresh();
}

AIPrintAssistantPanel::AIPrintAssistantPanel(wxWindow* parent, Plater* plater, std::function<void()> close)
    : wxPanel(parent), m_plater(plater), m_timer(this)
{
    auto& config = *wxGetApp().app_config;
    for (const auto provider : AI::PROVIDERS)
        if (config.get("ai_print_assistant", "provider") == AI::provider_id(provider))
            m_provider = provider;
    m_model = config.get("ai_print_assistant", std::string("model_") + AI::provider_id(m_provider));
    if (m_model.empty())
        m_model = AI::provider_info(m_provider).default_model;
    std::string credential_error;
    if (config.get("ai_print_assistant", std::string("key_saved_") + AI::provider_id(m_provider)) == "1") {
        try {
            m_key = AI::load_api_key(m_provider, data_dir());
        } catch (const std::exception& error) {
            credential_error = error.what();
        }
    }
    SetFont(Label::Body_14);
    SetMinSize(FromDIP(wxSize(340, -1)));
    style_window(this);
    auto* root = new wxBoxSizer(wxVERTICAL);
    SetSizer(root);

    auto* header = new wxBoxSizer(wxHORIZONTAL);
    header->Add(add_label(this, _L("Assistant"), Label::Head_16), 1, wxALIGN_CENTER_VERTICAL);
    m_new = assistant_button(this, _L("New chat"));
    m_new->SetToolTip(_L("Start a new conversation"));
    m_settings = assistant_button(this, wxEmptyString, false, "settings");
    m_settings->SetName(_L("Assistant settings"));
    m_settings->SetToolTip(_L("Assistant settings"));
    auto* hide = assistant_button(this, wxString::FromUTF8("\xC3\x97"));
    hide->SetName(_L("Hide assistant"));
    hide->SetToolTip(_L("Hide assistant"));
    header->Add(m_new, 0, wxRIGHT, FromDIP(6));
    header->Add(m_settings, 0, wxRIGHT, FromDIP(6));
    header->Add(hide);
    root->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    m_connection = add_label(this,
                             from_utf8(AI::provider_info(m_provider).name) +
                                 (m_key.empty() ? _L("  /  Set up in Settings") : _L("  /  Ready")),
                             Label::Body_11, true);
    m_connection->SetToolTip(from_utf8(m_model));
    root->Add(m_connection, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    root->AddSpacer(FromDIP(12));
    auto* separator = new wxPanel(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(-1, 1)));
    style_window(separator, wxColour("#EEEEEE"));
    root->Add(separator, 0, wxEXPAND);

    m_body = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    style_window(m_body);
    m_body->SetScrollRate(0, FromDIP(12));
    m_messages = new wxBoxSizer(wxVERTICAL);
    m_body->SetSizer(m_messages);
    root->Add(m_body, 1, wxEXPAND);

    // A single persistent action bar owns the complete preview, not each step.
    m_preview_bar = new wxPanel(this);
    style_window(m_preview_bar, wxColour("#F8F8F8"));
    auto* preview_layout = new wxBoxSizer(wxVERTICAL);
    m_preview_bar->SetSizer(preview_layout);
    m_preview_label = add_label(m_preview_bar, _L("Live preview"), Label::Body_12);
    preview_layout->Add(m_preview_label, 0, wxEXPAND | wxALL, FromDIP(8));
    auto* preview_actions = new wxBoxSizer(wxHORIZONTAL);
    m_apply               = assistant_button(m_preview_bar, _L("Apply changes"), true);
    m_dismiss             = assistant_button(m_preview_bar, _L("Dismiss"));
    m_revert              = assistant_button(m_preview_bar, _L("Revert changes"));
    preview_actions->Add(m_apply, 0, wxRIGHT, FromDIP(6));
    preview_actions->Add(m_dismiss, 0, wxRIGHT, FromDIP(6));
    preview_actions->Add(m_revert);
    preview_layout->Add(preview_actions, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    root->Add(m_preview_bar, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    m_preview_bar->Hide();
    m_apply->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { accept_preview(); });
    m_dismiss->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { restore_preview(); });
    m_revert->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { restore_preview(); });

    // One bordered composer contains the attachment tray, text entry and actions.
    m_composer = new StaticBox(this);
    m_composer->SetCornerRadius(FromDIP(8));
    m_composer->SetBackgroundColor(StateColor(wxColour("#FFFFFF")));
    m_composer->SetBorderColor(StateColor(std::make_pair(wxColour("#009688"), int(StateColor::Focused)),
                                          std::make_pair(wxColour("#DBDBDB"), int(StateColor::Normal))));
    auto* input = new wxBoxSizer(wxVERTICAL);
    m_composer->SetSizer(input);
    root->Add(m_composer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    m_attachments = new wxPanel(m_composer);
    style_window(m_attachments);
    auto* attachments = new wxBoxSizer(wxHORIZONTAL);
    m_image_list      = new wxListBox(m_attachments, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(100, 54)), 0, nullptr, wxBORDER_NONE);
    m_image_list->SetFont(Label::Body_12);
    style_window(m_image_list);
    m_image_preview = new wxStaticBitmap(m_attachments, wxID_ANY, wxNullBitmap, wxDefaultPosition, FromDIP(wxSize(80, 54)));
    m_remove_image  = assistant_button(m_attachments, _L("Remove"));
    attachments->Add(m_image_preview, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(8));
    attachments->Add(m_image_list, 1, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    attachments->Add(m_remove_image, 0, wxALIGN_CENTER_VERTICAL);
    m_attachments->SetSizer(attachments);
    m_attachments->Hide();
    input->Add(m_attachments, 0, wxEXPAND | wxALL, FromDIP(10));

    // Use a normal label: Windows' native multiline editor does not paint cue banners.
    auto* prompt_label = add_label(m_composer, _L("Ask about your print"), Label::Body_12, true);
    input->Add(prompt_label, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    m_prompt = new wxTextCtrl(m_composer, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(-1, 60)),
                              wxTE_MULTILINE | wxBORDER_NONE);
    m_prompt->SetFont(Label::Body_14);
    style_window(m_prompt);
    m_prompt->SetName(_L("Message the print assistant"));
    input->Add(m_prompt, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));

    auto* compose = new wxBoxSizer(wxHORIZONTAL);
    m_add_images  = assistant_button(m_composer, _L("+ Images"));
    m_add_images->SetToolTip(_L("Attach PNG or JPEG images"));
    compose->Add(m_add_images, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    m_capture_view = assistant_button(m_composer, _L("3D View"));
    m_capture_view->SetToolTip(_L("Capture the current 3D view as an attachment"));
    compose->Add(m_capture_view, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    m_scope = new ComboBox(m_composer, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(130, 30)), 0, nullptr, wxCB_READONLY);
    m_scope->SetFont(Label::Body_12);
    m_scope->SetCornerRadius(FromDIP(4));
    m_scope->SetMinSize(FromDIP(wxSize(100, 30)));
    for (const auto& label : {_L("Object"), _L("Global process"), _L("Global filament")})
        m_scope->Append(label);
    m_scope->SetSelection(0);
    m_scope->SetToolTip(_L("Choose Object for individual overrides, or a Global scope to edit the shared preset."));
    style_window(m_scope->GetTextCtrl());
    compose->Add(m_scope, 1, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    m_send = assistant_button(m_composer, _L("Send"), true);
    m_stop = assistant_button(m_composer, _L("Stop"));
    compose->Add(m_send, 0, wxALIGN_CENTER_VERTICAL);
    compose->Add(m_stop, 0, wxALIGN_CENTER_VERTICAL);
    input->Add(compose, 0, wxEXPAND | wxALL, FromDIP(8));
    m_status = add_label(this, credential_error.empty() ? _L("Enter to send / Shift+Enter for a new line") : from_utf8(credential_error),
                         Label::Body_11, true);
    m_status->SetWindowStyleFlag(m_status->GetWindowStyleFlag() | LB_AUTO_WRAP);
    root->Add(m_status, 0, wxEXPAND | wxALL, FromDIP(12));

    m_send->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { request_proposal(); });
    m_prompt->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
        if ((event.GetKeyCode() == WXK_RETURN || event.GetKeyCode() == WXK_NUMPAD_ENTER) && !event.ShiftDown()) {
            if (!busy())
                request_proposal();
        } else
            event.Skip();
    });
    auto focus_border = [this](wxFocusEvent& event) {
        m_composer->SetBorderColor(StateColor(wxColour(event.GetEventType() == wxEVT_SET_FOCUS ? "#009688" : "#DBDBDB")));
        event.Skip();
    };
    m_prompt->Bind(wxEVT_SET_FOCUS, focus_border);
    m_prompt->Bind(wxEVT_KILL_FOCUS, focus_border);
    m_stop->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { suspend(); });
    m_settings->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { settings(); });
    m_new->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { new_chat(); });
    hide->Bind(wxEVT_BUTTON, [close](wxCommandEvent&) { close(); });
    m_capture_view->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { capture_3d_view(); });
    m_remove_image->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { remove_image(); });
    m_image_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { preview_image(); });
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (m_mcp_wait)
            poll_mcp_tool();
        else if (m_retry_at)
            poll_retry();
        else
            poll_request();
    });
    auto schedule_layout = [this](wxSizeEvent& event) {
        event.Skip();
        if (!m_layout_pending) {
            m_layout_pending = true;
            CallAfter([this] {
                m_layout_pending = false;
                layout_chat(false);
            });
        }
    };
    Bind(wxEVT_SIZE, schedule_layout);
    m_body->Bind(wxEVT_SIZE, [this, schedule_layout](wxSizeEvent& event) {
        // FitInside emits size events even when the viewport width is unchanged.
        // Only a width change can invalidate wrapping; avoid an endless layout queue.
        if (m_body_width != m_body->GetClientSize().x) {
            m_body_width = m_body->GetClientSize().x;
            schedule_layout(event);
        } else
            event.Skip();
    });
    Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
        // Native controls rescale themselves; refresh custom controls and cached HTML heights.
        std::function<void(wxWindow*)> rescale = [&](wxWindow* window) {
            if (auto* button = dynamic_cast<Button*>(window)) {
                button->Rescale();
                button->SetPaddingSize(FromDIP(wxSize(10, 5)));
                button->SetMinSize(FromDIP(wxSize(28, 30)));
                button->SetCornerRadius(FromDIP(5));
            } else if (auto* combo = dynamic_cast<ComboBox*>(window))
                combo->Rescale();
            for (auto* child : window->GetChildren())
                rescale(child);
        };
        rescale(this);
        m_body->SetScrollRate(0, FromDIP(12));
        m_prompt->SetMinSize(FromDIP(wxSize(-1, 60)));
        m_composer->SetCornerRadius(FromDIP(8));
        CallAfter([this] { update_theme(); });
        event.Skip();
    });
    if (m_plater)
        m_plater->ai_preview_session().set_listener([this](bool externally_ended, bool was_pending, const std::string& changed_by) {
            on_preview_session_changed(externally_ended, was_pending, changed_by);
        });
    new_chat();
}

wxPanel* AIPrintAssistantPanel::add_card(const wxString& title, bool user)
{
    auto* card = new wxPanel(m_body);
    style_window(card, wxColour(user ? "#F8F8F8" : "#FFFFFF"));
    card->SetSizer(new wxBoxSizer(wxVERTICAL));
    auto* heading = add_label(card, title, Label::Head_13);
    card->GetSizer()->Add(heading, 0, wxEXPAND | wxALL, FromDIP(10));
    m_messages->Add(card, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    return card;
}

wxHtmlWindow* AIPrintAssistantPanel::add_text(wxWindow* parent, const wxString& text)
{
    auto* label = new wxHtmlWindow(parent, wxID_ANY, wxDefaultPosition, wxSize(1, 20), wxHW_SCROLLBAR_NEVER);
    // wxHtmlWindow owns a scroll helper even with its scrollbars disabled. It
    // consumes wheel events instead of scrolling the surrounding transcript.
    label->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& event) {
        wxMouseEvent forwarded(event);
        forwarded.SetEventObject(m_body);
        forwarded.SetId(m_body->GetId());
        m_body->GetEventHandler()->ProcessEvent(forwarded);
    });
    label->Bind(wxEVT_HTML_LINK_CLICKED, [](wxHtmlLinkEvent& event) {
        const auto url = to_utf8(event.GetLinkInfo().GetHref());
        if (AI::chat_markdown_web_link(url))
            wxLaunchDefaultBrowser(from_utf8(url));
    });
    label->SetBorders(0);
    label->SetBackgroundColour(parent->GetBackgroundColour());
    const int fs      = Label::Body_14.GetPointSize();
    const int sizes[] = {fs, fs, fs, fs + 1, fs + 2, fs + 3, fs + 4};
    label->SetFonts(Label::Body_14.GetFaceName(), code_font().GetFaceName(), sizes);
    parent->GetSizer()->Add(label, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    m_texts.push_back({label, text});
    return label;
}
void AIPrintAssistantPanel::set_text(wxHtmlWindow* label, const wxString& text)
{
    for (auto& block : m_texts)
        if (block.label == label) {
            block.text = text;
            break;
        }
}
void AIPrintAssistantPanel::add_message(const wxString& title, const wxString& text)
{
    add_text(add_card(title), text);
    layout_chat();
}
void AIPrintAssistantPanel::layout_chat(bool scroll)
{
    if (!m_body)
        return;
    int scroll_x, scroll_y, unit_x, unit_y;
    m_body->GetViewStart(&scroll_x, &scroll_y);
    m_body->GetScrollPixelsPerUnit(&unit_x, &unit_y);
    const bool follow = scroll && scroll_y * unit_y + m_body->GetClientSize().y >= m_body->GetVirtualSize().y - FromDIP(36);
    Layout();
    m_body->Layout();
    for (auto& block : m_texts) {
        // Collapsed activity may contain large tool histories. Render only when
        // opened, after its parents have their actual width.
        if (!block.label->IsShownOnScreen())
            continue;
        const int width = std::max(FromDIP(180), block.label->GetParent()->GetClientSize().x - FromDIP(20));
        if (block.width == width && block.rendered == block.text)
            continue;
        block.label->SetSize(wxSize(width, block.label->GetSize().y));
        const auto            background = block.label->GetParent()->GetBackgroundColour();
        const auto            foreground = assistant_color(wxColour("#262E30"));
        AI::ChatMarkdownStyle markdown;
        markdown.background = to_utf8(background.GetAsString(wxC2S_HTML_SYNTAX));
        markdown.foreground = to_utf8(foreground.GetAsString(wxC2S_HTML_SYNTAX));
        markdown.inset      = to_utf8(assistant_color(wxColour("#F8F8F8")).GetAsString(wxC2S_HTML_SYNTAX));
        // The theme's accent is a button fill, too dark for link text on dark backgrounds.
        markdown.link           = background.GetLuminance() < 0.5 ? "#5ACABB" : "#00796B";
        markdown.compact_tables = width < FromDIP(420);
        const wxFont mono       = code_font();
        wxCoord      code_width = 0;
        block.label->GetTextExtent("0000000000", &code_width, nullptr, nullptr, nullptr, &mono);
        markdown.code_columns = unsigned(std::max(16, (width - FromDIP(24)) * 10 / std::max(1, code_width)));
        block.label->SetPage(from_utf8(AI::chat_markdown_html(to_utf8(block.text), markdown)));
        // SetPage resets the HTML window background; restore it after parsing too.
        block.label->SetBackgroundColour(background);
        block.label->SetForegroundColour(foreground);
        block.label->SetMinSize(wxSize(1, block.label->GetInternalRepresentation()->GetHeight() + FromDIP(4)));
        block.width    = width;
        block.rendered = block.text;
    }
    m_body->Layout();
    m_body->FitInside();
    Layout();
    if (follow)
        m_body->Scroll(-1, m_body->GetVirtualSize().y);
}

void AIPrintAssistantPanel::begin_activity()
{
    if (m_activity)
        return;
    auto activity   = std::make_shared<Activity>();
    activity->panel = new wxPanel(m_body);
    style_window(activity->panel);
    activity->panel->SetSizer(new wxBoxSizer(wxVERTICAL));
    activity->toggle  = activity_button(activity->panel, wxEmptyString);
    activity->content = new wxPanel(activity->panel);
    style_window(activity->content);
    activity->content->SetSizer(new wxBoxSizer(wxVERTICAL));
    activity->status = add_label(activity->content, _L("Thinking..."), Label::Body_12, true);
    activity->content->GetSizer()->Add(activity->status, 0, wxEXPAND | wxALL, FromDIP(10));
    activity->content->Hide();
    activity->panel->GetSizer()->Add(activity->toggle, 0, wxEXPAND);
    activity->panel->GetSizer()->Add(activity->content, 0, wxEXPAND | wxLEFT, FromDIP(8));
    m_messages->Add(activity->panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    activity->toggle->Bind(wxEVT_BUTTON, [this, activity](wxCommandEvent&) {
        activity->content->Show(!activity->content->IsShown());
        refresh_activity(activity);
        layout_chat(false);
    });
    m_activity = std::move(activity);
    update_activity(_L("Thinking..."));
}

void AIPrintAssistantPanel::refresh_activity(const std::shared_ptr<Activity>& activity)
{
    auto title = activity->title;
    if (activity->tools == 1)
        title += _L(" · 1 tool");
    else if (activity->tools)
        title += wxString::Format(_L(" · %d tools"), activity->tools);
    if (activity->errors)
        title += wxString::Format(_L(" · %d failed"), activity->errors);
    activity->toggle->SetLabel(disclosure_label(title, activity->content->IsShown()));
    activity->toggle->SetToolTip(activity->content->IsShown() ? _L("Hide activity") : _L("Show working status and tool calls"));
}

void AIPrintAssistantPanel::update_activity(const wxString& status)
{
    if (!m_activity)
        return;
    m_activity->title = status;
    m_activity->status->SetLabel(status);
    refresh_activity(m_activity);
}

void AIPrintAssistantPanel::finish_activity(const wxString& status, bool hide_empty)
{
    if (!m_activity)
        return;
    update_activity(status);
    m_activity->status->Show(!m_activity->tools && !m_activity->has_updates);
    if (hide_empty && !m_activity->tools && !m_activity->has_updates)
        m_activity->panel->Hide();
    m_activity.reset();
    m_stream_card = nullptr;
    m_stream_text = nullptr;
}

void AIPrintAssistantPanel::render_stream()
{
    const auto text        = from_utf8(m_stream->text());
    const bool using_tools = !m_stream->active_tools().empty();
    update_activity(using_tools          ? _L("Using tools...") :
                    !text.empty()        ? _L("Responding...") :
                    m_stream->thinking() ? _L("Thinking...") :
                                           _L("Working..."));
    if (!text.empty() && !m_stream_card) {
        m_stream_card = add_card(_L("Assistant"));
        m_stream_text = add_text(m_stream_card, text);
    } else if (m_stream_text)
        set_text(m_stream_text, text);
    if (using_tools && m_stream_card && m_stream_card->GetParent() == m_body) {
        // A streamed preamble becomes an intermediate update once tools arrive.
        // Keep only the final answer outside the activity disclosure.
        m_messages->Detach(m_stream_card);
        m_stream_card->Reparent(m_activity->content);
        m_activity->content->GetSizer()->Add(m_stream_card, 0, wxEXPAND | wxTOP, FromDIP(4));
        auto* heading = static_cast<Label*>(m_stream_card->GetChildren().GetFirst()->GetData());
        heading->SetLabel(_L("Update"));
        heading->SetFont(Label::Body_12);
        m_activity->has_updates = true;
    }
}

void AIPrintAssistantPanel::add_tool_card(const AI::ChatToolCall& call, const json& result, bool error)
{
    wxString title;
    for (const auto& def : m_mcp_tools) {
        if (def.llm_name == call.name) {
            if (const auto cmd = Mcp::NativeCommands::instance().lookup(def.real_key))
                title = from_utf8(cmd->title.empty() ? cmd->key : cmd->title);
            else
                title = from_utf8(def.real_key);
            break;
        }
    }
    if (title.empty()) {
        if (const auto cmd = Mcp::NativeCommands::instance().lookup(call.name))
            title = from_utf8(cmd->title.empty() ? cmd->key : cmd->title);
        else
            title = from_utf8(call.name);
    }
    if (error)
        title += _L(" — failed");
    begin_activity();
    ++m_activity->tools;
    m_activity->errors += error ? 1 : 0;
    auto* card = new wxPanel(m_activity->content);
    style_window(card);
    card->SetSizer(new wxBoxSizer(wxVERTICAL));
    m_activity->content->GetSizer()->Add(card, 0, wxEXPAND | wxBOTTOM, FromDIP(2));
    auto* details = activity_button(card, disclosure_label(title, false));
    auto* content = new wxPanel(card);
    style_window(content);
    content->SetSizer(new wxBoxSizer(wxVERTICAL));
    const auto text = json({{"arguments", call.arguments}, {"result", result}}).dump(2);
    // Allocate the raw JSON control only if this particular tool is expanded.
    const auto summary = error ? from_utf8(result.value("message", "")) : m_tool_summary;
    content->Hide();
    card->GetSizer()->Add(details, 0, wxEXPAND);
    card->GetSizer()->Add(content, 0, wxEXPAND | wxLEFT | wxBOTTOM, FromDIP(10));
    details->Bind(wxEVT_BUTTON, [this, details, content, title, summary, text, name = call.name](wxCommandEvent&) {
        if (content->GetChildren().empty()) {
            if (!summary.empty())
                add_text(content, summary);
            auto* raw = new wxTextCtrl(content, wxID_ANY, from_utf8(name + "\n" + text), wxDefaultPosition, FromDIP(wxSize(-1, 170)),
                                       wxTE_MULTILINE | wxTE_READONLY | wxBORDER_NONE);
            raw->SetFont(Label::Body_12);
            style_window(raw, wxColour("#F8F8F8"));
            content->GetSizer()->Add(raw, 0, wxEXPAND | wxALL, FromDIP(10));
        }
        content->Show(!content->IsShown());
        details->SetLabel(disclosure_label(title, content->IsShown()));
        layout_chat(false);
    });
    refresh_activity(m_activity);
    layout_chat();
}

void AIPrintAssistantPanel::settings()
{
    wxDialog dialog(this, wxID_ANY, _L("Assistant settings"), wxDefaultPosition, FromDIP(wxSize(490, 430)),
                    wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    dialog.SetFont(Label::Body_14);
    style_window(&dialog);
    auto* root = new wxBoxSizer(wxVERTICAL);
    root->Add(add_label(&dialog, _L("Connect your assistant"), Label::Head_18), 0, wxALL, FromDIP(16));
    auto* grid = new wxFlexGridSizer(2, FromDIP(10), FromDIP(10));
    grid->AddGrowableCol(1);
    auto label = [&](const wxString& text) { grid->Add(add_label(&dialog, text, Label::Body_13), 0, wxALIGN_CENTER_VERTICAL); };
    label(_L("Provider"));
    auto* provider = new ComboBox(&dialog, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(-1, 32)), 0, nullptr, wxCB_READONLY);
    provider->SetCornerRadius(FromDIP(4));
    for (size_t i = 0; i < AI::PROVIDERS.size(); ++i) {
        provider->Append(from_utf8(AI::provider_info(AI::PROVIDERS[i]).name));
        if (AI::PROVIDERS[i] == m_provider)
            provider->SetSelection(static_cast<int>(i));
    }
    grid->Add(provider, 1, wxEXPAND);
    label(_L("API key"));
    auto* key_input = new TextInput(&dialog, from_utf8(m_key), {}, {}, wxDefaultPosition, FromDIP(wxSize(-1, 32)), wxTE_PASSWORD);
    key_input->SetCornerRadius(FromDIP(4));
    auto* key = key_input->GetTextCtrl();
    key->SetHint(_L("Paste your API key"));
    grid->Add(key_input, 1, wxEXPAND);
    label(_L("Model"));
    auto* model_input = new TextInput(&dialog, from_utf8(m_model), {}, {}, wxDefaultPosition, FromDIP(wxSize(-1, 32)));
    model_input->SetCornerRadius(FromDIP(4));
    auto* model = model_input->GetTextCtrl();
    grid->Add(model_input, 1, wxEXPAND);
    label(_L("API endpoint"));
    auto* endpoint = add_label(&dialog, endpoint_label(m_provider), Label::Body_12, true);
    endpoint->Wrap(FromDIP(320));
    grid->Add(endpoint, 1, wxEXPAND);
    root->Add(grid, 0, wxEXPAND | wxALL, FromDIP(16));
    auto* disclosure =
        add_label(&dialog,
                  _L("Messages, images, model summaries, lettering, filament recipes and public settings (including custom G-code) go to "
                     "your provider. The Snapmaker AI Gateway and OpenRouter forward them to the provider of the model you choose. "
                     "API usage is billed by the provider. Keys are saved per provider in your operating system's "
                     "credential store. Clear the key and Save to remove it."),
                  Label::Body_12, true);
    disclosure->Wrap(FromDIP(440));
    root->Add(disclosure, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));
    root->AddStretchSpacer();
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    auto* cancel  = assistant_button(&dialog, _L("Cancel"));
    auto* save    = assistant_button(&dialog, _L("Save"), true);
    cancel->SetId(wxID_CANCEL);
    save->SetId(wxID_OK);
    actions->AddStretchSpacer();
    actions->Add(cancel, 0, wxRIGHT, FromDIP(8));
    actions->Add(save);
    root->Add(actions, 0, wxEXPAND | wxALL, FromDIP(16));
    cancel->Bind(wxEVT_BUTTON, [&dialog](wxCommandEvent&) { dialog.EndModal(wxID_CANCEL); });
    save->Bind(wxEVT_BUTTON, [this, &dialog, provider, key, model](wxCommandEvent&) {
        try {
            const auto selected       = AI::PROVIDERS.at(provider->GetSelection());
            const auto selected_model = to_utf8(model->GetValue());
            AI::make_chat_request(selected, selected_model, json::array({AI::chat_user_message(selected, "validate")}));
            if (!m_history.empty() && (selected != m_provider || selected_model != m_model)) {
                new_chat();
                if (preview_session().pending())
                    return;
            }
            const auto api_key = to_utf8(key->GetValue().Strip(wxString::both));
            AI::save_api_key(selected, data_dir(), api_key);
            auto&             config = *wxGetApp().app_config;
            const std::string id     = AI::provider_id(selected);
            config.set("ai_print_assistant", "provider", id);
            config.set("ai_print_assistant", "model_" + id, selected_model);
            config.set("ai_print_assistant", "key_saved_" + id, std::string(api_key.empty() ? "0" : "1"));
            config.save();
            key->ChangeValue(from_utf8(api_key));
            dialog.EndModal(wxID_OK);
        } catch (const std::exception& error) {
            wxMessageBox(from_utf8(error.what()), _L("Assistant settings"), wxOK | wxICON_ERROR, &dialog);
        }
    });
    dialog.SetSizer(root);
    dialog.SetMinSize(FromDIP(wxSize(490, 430)));
    dialog.Fit();
    wxGetApp().UpdateDlgDarkUI(&dialog);
    dialog.CentreOnScreen();
    std::map<AI::Provider, std::pair<wxString, wxString>> drafts;
    auto                                                  displayed_provider = m_provider;
    provider->Bind(wxEVT_COMBOBOX, [provider, key, model, endpoint, &dialog, &drafts, &displayed_provider](wxCommandEvent&) {
        drafts[displayed_provider] = {key->GetValue(), model->GetValue()};
        displayed_provider         = AI::PROVIDERS.at(provider->GetSelection());
        const auto info            = AI::provider_info(displayed_provider);
        if (!drafts.count(displayed_provider)) {
            auto&             config = *wxGetApp().app_config;
            const std::string id     = AI::provider_id(displayed_provider);
            std::string       saved_key;
            if (config.get("ai_print_assistant", "key_saved_" + id) == "1") {
                try {
                    saved_key = AI::load_api_key(displayed_provider, data_dir());
                } catch (const std::exception& error) {
                    wxMessageBox(from_utf8(error.what()), _L("Assistant settings"), wxOK | wxICON_ERROR, &dialog);
                }
            }
            const auto saved_model     = config.get("ai_print_assistant", "model_" + id);
            drafts[displayed_provider] = {from_utf8(saved_key), from_utf8(saved_model.empty() ? info.default_model : saved_model)};
        }
        key->ChangeValue(drafts[displayed_provider].first);
        model->ChangeValue(drafts[displayed_provider].second);
        endpoint->SetLabel(endpoint_label(displayed_provider));
        endpoint->Wrap(dialog.FromDIP(320));
        dialog.Layout();
        dialog.Fit();
    });
    if (dialog.ShowModal() == wxID_OK) {
        const auto selected = AI::PROVIDERS.at(provider->GetSelection());
        m_provider          = selected;
        m_key               = to_utf8(key->GetValue());
        m_model             = to_utf8(model->GetValue());
        m_connection->SetLabel(from_utf8(std::string(AI::provider_info(m_provider).name)) +
                               (m_key.empty() ? _L("  /  Set up in Settings") : _L("  /  Ready")));
        m_connection->SetToolTip(from_utf8(m_model));
        m_status->SetLabel(_L("Enter to send / Shift+Enter for a new line"));
        m_prompt->SetFocus();
    }
}

void AIPrintAssistantPanel::new_chat()
{
    cancel_request();
    if (preview_session().pending() && !restore_preview(false))
        return;
    const bool edited = preview_session().consume_edited_flag();
    preview_session().reset();
    update_preview();
    m_stream_text = nullptr;
    m_stream_card = nullptr;
    m_activity.reset();
    m_tool_summary.clear();
    m_texts.clear();
    m_messages->Clear(true);
    m_history = json::array();
    m_images.clear();
    m_turn_images.clear();
    m_thumbnails.clear();
    m_image_list->Clear();
    m_attachments->Hide();
    m_prompt->Clear();
    m_welcome = add_card(_L("Let's work on your print"));
    static_cast<Label*>(m_welcome->GetChildren().GetFirst()->GetData())->SetFont(Label::Head_18);
    add_text(m_welcome, _L("Describe what you want to make or improve, or attach a photo. I can design new models, edit models, add "
                           "text, mix colors and adjust print settings."));
    auto* examples = new wxBoxSizer(wxVERTICAL);
    for (const auto& suggestion : {_L("Design a phone stand with a cable slot"), _L("Add hello to the top of this model"),
                                   _L("Help with a failed print")}) {
        auto* button = assistant_button(m_welcome, suggestion);
        examples->Add(button, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
        button->Bind(wxEVT_BUTTON, [this, suggestion](wxCommandEvent&) {
            m_prompt->ChangeValue(suggestion);
            m_prompt->SetInsertionPointEnd();
            m_prompt->SetFocus();
        });
    }
    m_welcome->GetSizer()->Add(examples, 0, wxEXPAND | wxALL, FromDIP(10));
    m_status->SetLabel(edited ? _L("Started fresh from the current project. The earlier preview changes were kept.") :
                                _L("Enter to send / Shift+Enter for a new line"));
    update_theme();
    set_busy(false);
}

void AIPrintAssistantPanel::set_busy(bool busy)
{
    m_send->Show(!busy);
    m_stop->Show(busy);
    m_scope->Enable(!busy);
    m_settings->Enable(!busy);
    m_add_images->Enable(!busy && m_images.size() < AI::MAX_IMAGES);
    if (m_capture_view)
        m_capture_view->Enable(!busy && m_images.size() < AI::MAX_IMAGES);
    m_remove_image->Enable(!busy && m_image_list->GetSelection() != wxNOT_FOUND);
    m_prompt->Enable(!busy);
    m_new->Enable(!busy);
    m_apply->Enable(!busy && preview_session().pending() && preview_session().steps() > 0);
    m_dismiss->Enable(preview_session().pending() && preview_session().steps() > 0);
    m_revert->Enable(!busy && preview_session().has_preview() && !preview_session().pending());
    m_composer->Layout();
    Layout();
}
void AIPrintAssistantPanel::show_error(const std::exception& error)
{
    add_message(_L("Something needs attention"), from_utf8(error.what()));
    m_status->SetLabel(_L("You can adjust your message and try again."));
}
void AIPrintAssistantPanel::cancel_request(const wxString& status)
{
    m_timer.Stop();
    m_retry_at.reset();
    if (m_result)
        m_result->cancelled.store(true);
    m_request.reset();
    m_result.reset();
    m_stream.reset();
    abandon_tools();
    finish_activity(status);
    set_busy(false);
}
void AIPrintAssistantPanel::request_proposal()
{
    try {
        auto prompt = to_utf8(m_prompt->GetValue());
        if (prompt.empty() && !m_images.empty())
            prompt = "What can you tell me about these images?";
        if (prompt.empty())
            return;
        if (prompt.size() > 8000)
            throw std::runtime_error("Please keep each message under 8000 UTF-8 bytes.");
        if (m_key.empty()) {
            settings();
            if (m_key.empty())
                return;
        }
        if (m_key.size() > 4096 || m_key.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("Check the API key in Settings.");
        if (m_history.size() >= 450)
            throw std::runtime_error("This conversation is full. Start a new chat to continue.");
        end_preview_if_edited();
        if (preview_session().consume_edited_flag())
            m_history.push_back(AI::chat_user_message(m_provider, PROJECT_EDITED_EVENT));
        m_turn_images = m_images;
        std::optional<AI::Context> turn_context;
        try {
            turn_context = Ops::ai_capture_print_context(*m_plater, selected_scope(), {}, /*inspect=*/true, m_turn_images);
        } catch (const std::exception&) { /* General chat still works without supported print settings. */
        }
        if (m_welcome)
            m_welcome->Hide();
        auto* card = add_card(_L("You"), true);
        add_text(card, from_utf8(prompt));
        for (const auto& thumbnail : m_thumbnails)
            card->GetSizer()->Add(new wxStaticBitmap(card, wxID_ANY, thumbnail), 0, wxLEFT | wxBOTTOM, FromDIP(10));
        m_history.push_back(
            AI::chat_turn_message(m_provider, prompt, m_images, turn_context ? &*turn_context : nullptr, ai_plate_context(*m_plater)));
        m_prompt->Clear();
        m_images.clear();
        m_thumbnails.clear();
        m_image_list->Clear();
        m_attachments->Hide();
        refresh_mcp_tools();
        m_rounds = 0;
        begin_activity();
        start_request();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}
void AIPrintAssistantPanel::start_request(bool retry)
{
    if (!retry) {
        if (++m_rounds > 32)
            throw std::runtime_error("The assistant reached this message's work limit. The preview is still available: send Continue "
                                     "to finish, Apply to keep it, or Dismiss to remove it.");
        m_attempt = 0;
    }
    const auto body = AI::make_mcp_chat_request(m_provider, m_model, m_history, m_mcp_tools);
    m_stream        = std::make_unique<AI::ChatStream>(m_provider, m_key);
    m_consumed      = 0;
    m_stream_card   = nullptr;
    m_stream_text   = nullptr;
    update_activity(_L("Thinking..."));
    m_result     = std::make_shared<RequestResult>();
    auto result  = m_result;
    auto request = Http::post_external(AI::provider_info(m_provider).endpoint);
    if (AI::uses_chat_completions(m_provider))
        request.header("Authorization", "Bearer " + m_key);
    else
        request.header("anthropic-version", "2023-06-01").header("x-api-key", m_key);
    // A busy provider may queue the request and send only keep-alive comments for
    // minutes, so the reply fails when nothing arrives rather than after a fixed time.
    m_request_since = std::chrono::steady_clock::now();
    m_request       = request.header("Content-Type", "application/json")
                    .timeout_connect(15)
                    .timeout_idle(90)
                    .timeout_max(30 * 60)
                    .size_limit(AI::MAX_CHAT_RESPONSE_BYTES)
                    .on_header_callback([result](std::string headers) {
                        std::lock_guard<std::mutex> lock(result->mutex);
                        result->headers = headers.substr(0, 16 * 1024);
                    })
                    .set_post_body(body)
                    .on_progress([result](Http::Progress progress, bool& cancel) {
                        cancel = result->cancelled.load();
                        if (!cancel) {
                            // The buffer only grows; copy just the new part.
                            std::lock_guard<std::mutex> lock(result->mutex);
                            if (!result->done && progress.buffer.size() > result->body.size())
                                result->body.append(progress.buffer, result->body.size(), std::string::npos);
                        }
                    })
                    .on_complete([result](std::string body, unsigned) {
                        std::lock_guard<std::mutex> lock(result->mutex);
                        result->body = std::move(body);
                        result->done = true;
                    })
                    .on_error(
                        [result, provider = m_provider, api_key = m_key](std::string body, std::string transport_error, unsigned status) {
                            std::lock_guard<std::mutex> lock(result->mutex);
                            result->error  = AI::provider_error(provider, status, body, api_key, transport_error);
                            result->status = status;
                            result->done   = true;
                        })
                    .perform();
    set_busy(true);
    m_status->SetLabel(_L("Working..."));
    layout_chat();
    m_timer.Start(100);
}
void AIPrintAssistantPanel::poll_request()
{
    if (!m_result)
        return;
    const auto provider = from_utf8(AI::provider_info(m_provider).name);
    // After the last retry, the error says how often the request was sent.
    auto failure = [this](const std::string& error) {
        return m_attempt ? error + "\nTried " + std::to_string(m_attempt + 1) + " times." : error;
    };
    try {
        std::string delta, error, headers;
        unsigned    status = 0;
        bool        done;
        {
            std::lock_guard<std::mutex> lock(m_result->mutex);
            done    = m_result->done;
            error   = m_result->error;
            status  = m_result->status;
            headers = m_result->headers;
            if (m_result->body.size() > m_consumed) {
                delta      = m_result->body.substr(m_consumed);
                m_consumed = m_result->body.size();
            }
        }
        if (!error.empty()) {
            const auto reason = status == 0   ? wxString::Format(_L("Could not reach %s"), provider) :
                                status == 429 ? wxString::Format(_L("%s is limiting requests"), provider) :
                                                wxString::Format(_L("%s is busy (HTTP %u)"), provider, status);
            if (schedule_retry(AI::retryable_status(status), headers, reason))
                return;
            throw std::runtime_error(failure(error));
        }
        if (!delta.empty()) {
            m_stream->feed(delta);
            render_stream();
            layout_chat();
        }
        // A busy provider can hold the request in a queue, sending only keep-alive comments.
        if (!done && !m_stream->thinking() && m_stream->text().empty() && m_stream->active_tools().empty()) {
            const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_request_since);
            if (waited.count() >= 10)
                update_activity(wxString::Format(_L("Waiting for %s to respond... %ds"), provider, int(waited.count())));
        }
        if (!done)
            return;
        m_stream->finish();
        const auto calls    = m_stream->tool_calls();
        const auto response = m_stream->assistant_message();
        render_stream();
        const bool empty = calls.empty() && m_stream->text().empty();
        if (empty)
            add_message(_L("Assistant"), _L("No answer was returned."));
        m_timer.Stop();
        m_result.reset();
        m_request.reset();
        m_stream.reset();
        // Providers reject a replayed assistant message that has no content.
        if (!empty)
            m_history.push_back(response);
        if (!calls.empty()) {
            m_tool_queue.assign(calls.begin(), calls.end());
            run_tools();
        } else {
            finish_activity(_L("Activity"), true);
            set_busy(false);
            m_status->SetLabel(preview_session().pending() ? _L("Preview ready. Apply keeps it; Dismiss removes it.") : _L("Ready"));
            layout_chat();
            m_prompt->SetFocus();
        }
    } catch (const AI::StreamError& error) {
        if (schedule_retry(error.retryable, {}, wxString::Format(_L("%s is overloaded"), provider)))
            return;
        cancel_request(_L("Interrupted"));
        show_error(std::runtime_error(failure(error.what())));
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

// Busy, overloaded and dropped requests are sent again after a pause while the
// reply has shown nothing: no tool has run and no text would need replacing.
bool AIPrintAssistantPanel::schedule_retry(bool retryable, const std::string& headers, const wxString& reason)
{
    const bool shown = m_stream && (!m_stream->text().empty() || !m_stream->active_tools().empty());
    if (!retryable || shown || m_attempt >= AI::MAX_RETRIES)
        return false;
    const int seconds = AI::retry_delay_seconds(m_attempt, headers);
    ++m_attempt;
    m_timer.Stop();
    if (m_result)
        m_result->cancelled.store(true);
    m_request.reset();
    m_result.reset();
    m_stream.reset();
    m_retry_at     = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    m_retry_reason = reason;
    poll_retry();
    m_timer.Start(250);
    return true;
}

void AIPrintAssistantPanel::poll_retry()
{
    if (!m_retry_at)
        return;
    const auto left = std::chrono::ceil<std::chrono::seconds>(*m_retry_at - std::chrono::steady_clock::now()).count();
    if (left > 0) {
        update_activity(wxString::Format(_L("%s. Retrying in %ds (attempt %d of %d)..."), m_retry_reason, int(left), m_attempt + 1,
                                         AI::MAX_RETRIES + 1));
        m_status->SetLabel(_L("Waiting to retry. Stop cancels the request."));
        return;
    }
    m_retry_at.reset();
    try {
        start_request(true);
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

void AIPrintAssistantPanel::run_tools()
{
    while (!m_tool_queue.empty()) {
        const auto call = m_tool_queue.front();
        m_tool_queue.pop_front();
        m_tool_summary.clear();
        json result;
        bool failed = false;
        try {
            end_preview_if_edited();
            if (dispatch_mcp_tool(call))
                return;
        } catch (const std::exception& error) {
            failed = true;
            result = {{"message", error.what()}};
        }
        record_tool_result(call, std::move(result), failed);
    }
    start_request();
}

// Shows a question on a card that stays in the transcript, so the user sees what
// was asked and answered, and pauses the tool queue until they choose.
void AIPrintAssistantPanel::ask(Confirmation                 confirmation,
                                const wxString&              title,
                                const std::vector<wxString>& texts,
                                const wxString&              accept,
                                const wxString&              decline,
                                const wxString&              status)
{
    auto* card = add_card(title);
    for (const auto& text : texts)
        add_text(card, text);
    auto* yes     = assistant_button(card, accept, true);
    auto* no      = assistant_button(card, decline);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->Add(yes, 0, wxRIGHT, FromDIP(6));
    actions->Add(no);
    card->GetSizer()->Add(actions, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    auto* outcome = add_label(card, wxEmptyString, Label::Body_12, true);
    outcome->Hide();
    card->GetSizer()->Add(outcome, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    yes->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { answer_confirmation(true); });
    no->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { answer_confirmation(false); });
    confirmation.accept  = yes;
    confirmation.decline = no;
    confirmation.outcome = outcome;
    m_confirmation       = std::move(confirmation);
    update_activity(_L("Waiting for your answer..."));
    set_busy(true);
    m_status->SetLabel(status);
    layout_chat();
}

void AIPrintAssistantPanel::answer_confirmation(bool accepted)
{
    if (!m_confirmation)
        return;
    try {
        auto confirmation = std::move(*m_confirmation);
        m_confirmation.reset();
        for (auto* button : {confirmation.accept.get(), confirmation.decline.get()})
            if (button)
                button->Disable();
        m_tool_summary.clear();
        json     result;
        bool     failed = false;
        wxString note;
        try {
            result = confirmation.answer(accepted, note);
        } catch (const std::exception& error) {
            failed = true;
            result = {{"message", error.what()}};
            note   = from_utf8(error.what());
        }
        if (confirmation.outcome) {
            confirmation.outcome->SetLabel(note);
            confirmation.outcome->Show();
        }
        if (m_mcp_wait) {
            layout_chat();
            return;
        }
        record_tool_result(confirmation.call, std::move(result), failed);
        update_activity(_L("Thinking..."));
        run_tools();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

void AIPrintAssistantPanel::refresh_mcp_tools()
{
    m_mcp_tools.clear();
    const auto&                 catalog = Mcp::NativeCommands::instance();
    const AiAssistantToolPolicy policy  = default_ai_tool_policy();

    auto to_def = [](const Automation::NativeCommand& cmd, const std::string& llm_name, bool is_plugin) {
        AI::ExternalToolDef def;
        def.llm_name         = llm_name;
        def.real_key         = cmd.key;
        def.description      = cmd.description.empty() ? cmd.title : cmd.description;
        def.input_schema     = cmd.input_schema;
        def.read_only        = cmd.read_only;
        def.destructive      = cmd.destructive;
        def.is_plugin        = is_plugin;
        def.supports_preview = cmd.input_schema.is_object() && cmd.input_schema.contains("properties") &&
                               cmd.input_schema["properties"].is_object() && cmd.input_schema["properties"].contains("preview");
        return def;
    };

    std::set<std::string> used_names;
    for (const std::string& key : policy.allow_tools) {
        if (policy.deny_tools.count(key))
            continue;
        if (const auto cmd = catalog.lookup(key)) {
            if (used_names.insert(cmd->key).second)
                m_mcp_tools.push_back(to_def(*cmd, cmd->key, false));
        }
    }

    if (policy.include_plugin_tools) {
        for (const auto& cmd : catalog.source_commands()) {
            if (!cmd || cmd->key.empty() || policy.deny_tools.count(cmd->key))
                continue;
            std::string llm_name = AI::encode_external_tool_name(cmd->key);
            if (!used_names.insert(llm_name).second) {
                for (int suffix = 2; suffix < 100; ++suffix) {
                    std::string candidate = llm_name.substr(0, std::min<size_t>(llm_name.size(), 58)) + "_" + std::to_string(suffix);
                    if (used_names.insert(candidate).second) {
                        llm_name = std::move(candidate);
                        break;
                    }
                }
            }
            m_mcp_tools.push_back(to_def(*cmd, std::move(llm_name), true));
        }
    }
}

void AIPrintAssistantPanel::launch_mcp_tool_worker(const AI::ChatToolCall&    call,
                                                   const AI::ExternalToolDef& def,
                                                   const json&                effective_args)
{
    auto* runtime = wxGetApp().ensure_automation_runtime();
    if (runtime == nullptr)
        throw std::runtime_error("Automation runtime is unavailable.");

    auto       state         = std::make_shared<McpToolCallState>();
    const bool accept_images = !AI::uses_chat_completions(m_provider);

    m_mcp_wait.emplace();
    m_mcp_wait->call           = call;
    m_mcp_wait->def            = def;
    m_mcp_wait->effective_args = effective_args;
    m_mcp_wait->state          = state;
    m_mcp_wait->since          = std::chrono::steady_clock::now();

    std::thread([runtime, key = def.real_key, args = effective_args, state, accept_images]() {
        try {
            auto res = runtime->core().call(key, args, {"ai_assistant", "builtin"});
            while (!res.is_error && res.data.is_object() && res.data.value("status", "") == "running" &&
                   res.data.contains("job") && res.data["job"].is_string()) {
                const std::string job_id = res.data["job"].get<std::string>();
                {
                    std::lock_guard<std::mutex> lock(state->job_mutex);
                    state->active_job_id = job_id;
                }
                if (state->cancelled.load()) {
                    runtime->jobs().cancel(job_id);
                    res = Automation::ToolResult::error("Cancelled by user.", {{"code", "cancelled"}});
                    break;
                }
                const auto rec = runtime->jobs().wait_for(job_id, std::chrono::milliseconds(500));
                if (rec && rec->status != Automation::JobStatus::Working && rec->status != Automation::JobStatus::InputRequired) {
                    res = rec->result;
                    break;
                }
            }
            {
                std::lock_guard<std::mutex> lock(state->job_mutex);
                state->active_job_id.clear();
            }

            state->is_error = res.is_error;
            if (res.data.is_object() && res.data.contains("code") && res.data["code"].is_string())
                state->error_code = res.data["code"].get<std::string>();

            if (res.is_error) {
                state->payload = {{"message", res.message.empty() ? "MCP tool failed." : res.message}};
                if (!res.data.is_null() && !res.data.empty())
                    state->payload["details"] = res.data;
            } else {
                state->payload = res.data;
            }
            if (accept_images && !res.images.empty())
                state->raw_images = std::move(res.images);
        } catch (const std::exception& ex) {
            state->is_error = true;
            state->payload  = {{"message", ex.what()}};
        } catch (...) {
            state->is_error = true;
            state->payload  = {{"message", "MCP tool execution threw an unknown exception."}};
        }
        state->done.store(true);
    }).detach();

    update_activity(wxString::Format(_L("Running %s..."), from_utf8(def.real_key)));
    set_busy(true);
    m_timer.Start(100);
}

bool AIPrintAssistantPanel::dispatch_mcp_tool(const AI::ChatToolCall& call)
{
    std::optional<AI::ExternalToolDef> resolved;
    for (const auto& item : m_mcp_tools) {
        if (item.llm_name == call.name) {
            resolved = item;
            break;
        }
    }
    const AiAssistantToolPolicy policy = default_ai_tool_policy();
    if (!resolved || policy.deny_tools.count(resolved->real_key))
        throw std::runtime_error("Tool '" + call.name + "' is not enabled in the AI assistant tool policy.");

    const AI::ExternalToolDef& def            = *resolved;
    json                       effective_args = call.arguments.is_object() ? call.arguments : json::object();

    if (def.supports_preview && !effective_args.contains("preview"))
        effective_args["preview"] = true;

    if (def.real_key == "settings_propose") {
        const AI::Scope   current_scope = selected_scope();
        const std::string cur_name      = AI::scope_name(current_scope);
        if (!effective_args.contains("scope") || !effective_args["scope"].is_string() || effective_args["scope"].get<std::string>().empty())
            effective_args["scope"] = cur_name;

        const std::string req_name = effective_args["scope"].get<std::string>();
        if (req_name != cur_name) {
            AI::Scope target_scope = AI::Scope::Object;
            if (req_name == "process")
                target_scope = AI::Scope::Process;
            else if (req_name == "filament")
                target_scope = AI::Scope::Filament;
            else if (req_name != "object")
                throw std::runtime_error("settings_propose scope must be 'object', 'process', or 'filament'.");

            std::string preset;
            if (target_scope != AI::Scope::Object) {
                auto* tab = wxGetApp().get_tab(target_scope == AI::Scope::Process ? Preset::TYPE_PRINT : Preset::TYPE_FILAMENT);
                if (!tab || !tab->get_config())
                    throw std::runtime_error("The requested preset is unavailable.");
                preset = tab->m_presets->get_edited_preset().name;
            }
            std::string reason = effective_args.value("explanation", std::string("Apply requested settings in " + req_name + " scope."));

            Confirmation confirmation;
            confirmation.call    = call;
            confirmation.stopped = {{"status", "stopped"},
                                    {"edit_scope", cur_name},
                                    {"message", "The user stopped the assistant without switching the edit scope."}};
            confirmation.answer  = [this, call, def, effective_args, current_scope, target_scope](bool accepted, wxString& note) -> json {
                if (!accepted) {
                    note = m_tool_summary = wxString::Format(_L("Kept the edit scope %s."), scope_label(current_scope));
                    return {{"status", "declined"},
                            {"edit_scope", AI::scope_name(current_scope)},
                            {"message", "The user kept the current edit scope. Do not alter settings in the declined scope."}};
                }
                m_scope->SetSelection(int(target_scope));
                note = wxString::Format(_L("Switched the edit scope to %s."), scope_label(target_scope));
                launch_mcp_tool_worker(call, def, effective_args);
                return {{"status", "dispatched"}};
            };
            ask(std::move(confirmation), _L("Change the edit scope?"),
                {wxString::Format(_L("The assistant wants to switch from **%s** to **%s** to run `settings_propose`."),
                                  scope_label(current_scope), scope_label(target_scope)),
                 from_utf8(reason),
                 target_scope == AI::Scope::Object ?
                     _L("Edits will be stored as overrides on individual objects; the shared presets stay unchanged.") :
                     wxString::Format(_L("Edits will change the shared preset \"%s\" and every object that uses it."), from_utf8(preset))},
                wxString::Format(_L("Switch to %s"), scope_label(target_scope)), wxString::Format(_L("Keep %s"), scope_label(current_scope)),
                _L("The assistant is waiting for you to confirm or keep the edit scope."));
            return true;
        }
    }

    bool     needs_confirm  = false;
    wxString confirm_title  = _L("Confirm MCP operation?");
    wxString confirm_detail = from_utf8(def.description);
    wxString confirm_status = _L("The assistant is waiting for your permission.");
    if (def.is_plugin && (!def.read_only || def.destructive)) {
        needs_confirm  = true;
        confirm_title  = _L("Run plugin operation?");
        confirm_detail = wxString::Format(_L("The assistant wants to run plugin command `%s`.\n\n%s"), from_utf8(def.real_key),
                                          from_utf8(def.description));
    } else if (def.destructive && !def.supports_preview) {
        needs_confirm  = true;
        confirm_title  = _L("Run destructive operation?");
        confirm_detail = wxString::Format(_L("The assistant wants to run `%s`, which modifies or deletes state outside preview.\n\n%s"),
                                          from_utf8(def.real_key), from_utf8(def.description));
    }

    if (needs_confirm) {
        Confirmation confirmation;
        confirmation.call    = call;
        confirmation.stopped = {{"status", "stopped"}, {"message", "The user stopped the assistant before allowing the operation."}};
        confirmation.answer  = [this, call, def, effective_args](bool accepted, wxString& note) -> json {
            if (!accepted) {
                note = m_tool_summary = _L("Operation cancelled.");
                return {{"status", "declined"}, {"tool", def.real_key}, {"message", "The user declined running this tool."}};
            }
            note = _L("Running tool...");
            launch_mcp_tool_worker(call, def, effective_args);
            return {{"status", "dispatched"}};
        };
        ask(std::move(confirmation), confirm_title, {confirm_detail, from_utf8(effective_args.dump(2))}, _L("Allow"), _L("Decline"),
            confirm_status);
        return true;
    }

    launch_mcp_tool_worker(call, def, effective_args);
    return true;
}

void AIPrintAssistantPanel::poll_mcp_tool()
{
    if (!m_mcp_wait)
        return;
    try {
        if (!m_mcp_wait->state->done.load()) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_mcp_wait->since);
            if (seconds.count() >= 2)
                update_activity(wxString::Format(_L("Running %s... %ds"), from_utf8(m_mcp_wait->def.real_key), int(seconds.count())));
            return;
        }
        m_timer.Stop();
        auto wait = std::move(*m_mcp_wait);
        m_mcp_wait.reset();

        json       payload  = std::move(wait.state->payload);
        const bool is_error = wait.state->is_error;

        if (is_error && wait.def.real_key == "settings_propose" && wait.state->error_code == "keep_default_confirmation_required" &&
            payload.is_object() && payload.contains("details") && payload["details"].is_object() &&
            payload["details"].contains("keys") && payload["details"]["keys"].is_array() && !payload["details"]["keys"].empty()) {
            const auto keys = payload["details"]["keys"];
            wxString   changes;
            for (const auto& item : keys) {
                if (!item.is_string())
                    continue;
                const std::string key_name = item.get<std::string>();
                const auto*       opt_def  = print_config_def.get(key_name);
                const std::string label    = opt_def ? opt_def->label : key_name;
                changes += from_utf8("- **" + label + "** (" + key_name + ")\n");
            }
            Confirmation confirmation;
            confirmation.call    = wait.call;
            confirmation.stopped = {{"status", "stopped"}, {"message", "The user stopped the assistant without answering. No settings changed."}};
            confirmation.answer  = [this, call = wait.call, def = wait.def, args = wait.effective_args, keys](bool accepted, wxString& note) mutable -> json {
                if (!accepted) {
                    note = m_tool_summary = _L("Kept the defaults; nothing was changed.");
                    return {{"status", "declined"},
                            {"kept_default", keys},
                            {"message", "The user kept these settings at their defaults. Propose other changes without them, and do not "
                                        "propose these settings again."}};
                }
                note = _L("Applying approved overrides...");
                json merged = json::array();
                if (args.contains("confirm_keep_default") && args["confirm_keep_default"].is_array())
                    merged = args["confirm_keep_default"];
                for (const auto& k : keys)
                    merged.push_back(k);
                args["confirm_keep_default"] = std::move(merged);
                launch_mcp_tool_worker(call, def, args);
                return {{"status", "dispatched"}};
            };
            ask(std::move(confirmation), _L("Change settings that normally keep their defaults?"),
                {_L("The defaults of these settings already print well, so the assistant changes them only with your approval:"), changes},
                _L("Allow the change"), _L("Keep the defaults"), _L("The assistant is waiting for you to allow the change or keep the defaults."));
            return;
        }

        if (payload.dump().size() > 96 * 1024) {
            std::string text = payload.dump();
            text.resize(96 * 1024);
            payload = {{"truncated", true}, {"excerpt", std::move(text)}};
        }

        if (is_error) {
            m_tool_summary = from_utf8(payload.value("message", wait.def.real_key + " failed"));
        } else {
            m_tool_summary = from_utf8(wait.def.real_key);
            if (payload.is_object()) {
                if (payload.contains("estimated_time_s") && payload["estimated_time_s"].is_number()) {
                    const int seconds = int(payload["estimated_time_s"].get<double>());
                    m_tool_summary    = wxString::Format(_L("Estimated print time: %dh %02dm"), seconds / 3600, seconds / 60 % 60);
                } else if (payload.contains("preview_steps") && payload["preview_steps"].is_number_integer()) {
                    m_tool_summary += wxString::Format(_L(" · Live preview step %d"), payload["preview_steps"].get<int>());
                } else if (payload.contains("name") && payload["name"].is_string()) {
                    m_tool_summary += " · " + from_utf8(payload["name"].get<std::string>());
                }
            }
        }

        std::vector<AI::ImageInput> images;
        if (!wait.state->raw_images.empty() && !AI::uses_chat_completions(m_provider)) {
            for (const auto& raw_img : wait.state->raw_images) {
                try {
                    const wxMemoryBuffer decoded = wxBase64Decode(raw_img.base64_data.data(), raw_img.base64_data.size());
                    if (decoded.GetDataLen() == 0)
                        continue;
                    std::string    bytes(static_cast<const char*>(decoded.GetData()), decoded.GetDataLen());
                    AI::ImageInput valid_img;
                    wxBitmap       unused_thumb;
                    prepare_image_attachment(bytes, FromDIP(80), FromDIP(54), valid_img, unused_thumb);
                    images.push_back(std::move(valid_img));
                } catch (const std::exception&) {
                }
                if (images.size() >= AI::MAX_IMAGES)
                    break;
            }
        }

        update_preview();
        record_tool_result(wait.call, std::move(payload), is_error, images);
        update_activity(_L("Thinking..."));
        run_tools();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

// Records a finished tool call. The history entry comes first: every tool call
// in it needs a result, whatever happens to the card.
void AIPrintAssistantPanel::record_tool_result(const AI::ChatToolCall& call, json result, bool failed, const std::vector<AI::ImageInput>& images)
{
    // A user message cannot sit between tool calls and their results.
    if (preview_session().consume_edited_flag() && result.is_object()) {
        result["application_event"] = PROJECT_EDITED_EVENT;
    }
    json message;
    try {
        message = AI::chat_tool_result(m_provider, call, result, failed, images);
    } catch (const std::exception&) {
        // Text that is not valid UTF-8 cannot be sent to the provider.
        failed  = true;
        result  = {{"message", "The tool result could not be encoded for the assistant."}};
        message = AI::chat_tool_result(m_provider, call, result, failed);
    }
    m_history.push_back(std::move(message));
    add_tool_card(call, result, failed);
}

// Every tool call in the history needs a result, or the provider rejects the next request.
void AIPrintAssistantPanel::abandon_tools()
{
    if (m_confirmation) {
        m_history.push_back(AI::chat_tool_result(m_provider, m_confirmation->call, m_confirmation->stopped, true));
        for (auto* button : {m_confirmation->accept.get(), m_confirmation->decline.get()})
            if (button)
                button->Disable();
        m_confirmation.reset();
    }
    if (m_mcp_wait) {
        m_mcp_wait->state->cancelled.store(true);
        std::string active_job;
        {
            std::lock_guard<std::mutex> lock(m_mcp_wait->state->job_mutex);
            active_job = m_mcp_wait->state->active_job_id;
        }
        if (!active_job.empty()) {
            if (auto* runtime = wxGetApp().automation_runtime())
                runtime->jobs().cancel(active_job);
        }
        m_history.push_back(AI::chat_tool_result(
            m_provider, m_mcp_wait->call,
            {{"status", "stopped"}, {"message", "The user stopped the assistant before the MCP tool finished."}}, true));
        m_mcp_wait.reset();
    }
    for (const auto& call : m_tool_queue)
        m_history.push_back(AI::chat_tool_result(m_provider, call, {{"message", "Not run: the user stopped the assistant."}}, true));
    m_tool_queue.clear();
}

void AIPrintAssistantPanel::on_preview_session_changed(bool externally_ended, bool was_pending, const std::string& changed_by)
{
    update_preview();
    if (!externally_ended)
        return;
    wxString detail = was_pending ?
        _L("The project changed outside the assistant, so the live preview ended. Your edits and the assistant's "
           "changes are both kept, and Undo steps back through model changes. Keep chatting to continue from the "
           "current model and settings, or start a new chat.") :
        _L("The project changed after you applied the assistant's changes, so Revert is no longer available. Undo "
           "steps back through model changes.");
    if (!changed_by.empty() && changed_by != "manual_edit")
        detail += "\n(" + from_utf8(changed_by) + ")";
    add_message(_L("Changed manually"), detail);
    m_status->SetLabel(_L("Changed manually. The assistant will use the current project."));
}

// Edits made outside the assistant end its preview instead of blocking the chat.
// Restoring the checkpoint would overwrite them, so both sets of changes stay,
// and Undo still steps back through them.
void AIPrintAssistantPanel::end_preview_if_edited()
{
    preview_session().invalidate_if_externally_edited(*m_plater, "manual_edit");
}

void AIPrintAssistantPanel::update_preview()
{
    const bool pending = preview_session().pending();
    const size_t steps = preview_session().steps();
    m_preview_bar->Show(preview_session().has_preview() && steps > 0);
    m_apply->Show(pending);
    m_dismiss->Show(pending);
    m_revert->Show(preview_session().has_preview() && !pending);
    m_preview_label->SetLabel(
        preview_session().has_preview() ? wxString::Format(pending ? _L("Live preview (%d)") : _L("Applied (%d)"), int(steps)) : _L("Live preview"));
    m_preview_bar->Layout();
    set_busy(busy());
}

void AIPrintAssistantPanel::accept_preview()
{
    try {
        if (!preview_session().has_preview() || busy())
            return;
        if (!preview_session().accept(*m_plater))
            return;
        m_status->SetLabel(_L("Changes applied."));
        add_message(_L("Changes applied"), _L("Kept all preview changes. Slice to inspect the print result."));
        m_history.push_back(AI::chat_user_message(m_provider, "[Application event] The user applied the complete live preview. "
                                                              "All previewed model, color and setting edits are accepted."));
    } catch (const std::exception& error) {
        show_error(error);
    }
}

bool AIPrintAssistantPanel::restore_preview(bool notify)
{
    try {
        if (!preview_session().has_preview())
            return true;
        cancel_request();
        bool pending = false;
        if (!preview_session().restore(*m_plater, &pending))
            return true;
        m_status->SetLabel(pending ? _L("Preview dismissed.") : _L("Changes reverted."));
        if (notify) {
            add_message(pending ? _L("Preview dismissed") : _L("Changes reverted"),
                        _L("Restored the models, colors and settings from before the preview."));
            m_history.push_back(AI::chat_user_message(m_provider, "[Application event] The entire assistant preview was removed. "
                                                                  "Models, mixing recipes and settings were restored."));
        }
        return true;
    } catch (const std::exception& error) {
        show_error(error);
        return false;
    }
}

AI::Scope AIPrintAssistantPanel::selected_scope() const
{
    switch (m_scope->GetSelection()) {
    case 1: return AI::Scope::Process;
    case 2: return AI::Scope::Filament;
    default: return AI::Scope::Object;
    }
}

static void prepare_image_attachment(const std::string& original, int thumb_w, int thumb_h, AI::ImageInput& out_input, wxBitmap& out_thumb)
{
    AI::validate_image_file(original);
    wxMemoryInputStream input(original.data(), original.size());
    wxImage             decoded;
    if (!decoded.LoadFile(input) || (decoded.GetType() != wxBITMAP_TYPE_PNG && decoded.GetType() != wxBITMAP_TYPE_JPEG))
        throw std::runtime_error("Could not read a PNG or JPEG image.");
    if (int64_t(decoded.GetWidth()) * decoded.GetHeight() > 40000000)
        throw std::runtime_error("Choose images of at most 40 megapixels.");
    const double scale = std::min(1., 1568. / std::max(decoded.GetWidth(), decoded.GetHeight()));
    if (scale < 1.)
        decoded.Rescale(std::max(1, int(decoded.GetWidth() * scale)), std::max(1, int(decoded.GetHeight() * scale)),
                        wxIMAGE_QUALITY_HIGH);
    // A new RGB image strips EXIF, file paths, and other original metadata.
    wxImage    clean(decoded.GetWidth(), decoded.GetHeight());
    const auto pixels = size_t(clean.GetWidth()) * clean.GetHeight();
    std::memcpy(clean.GetData(), decoded.GetData(), pixels * 3);
    if (decoded.HasAlpha()) {
        for (size_t i = 0; i < pixels; ++i)
            for (size_t channel = 0; channel < 3; ++channel)
                clean.GetData()[3 * i + channel] = static_cast<unsigned char>(
                    (int(clean.GetData()[3 * i + channel]) * decoded.GetAlpha()[i] + 255 * (255 - decoded.GetAlpha()[i])) / 255);
    }
    clean.SetOption(wxIMAGE_OPTION_QUALITY, 85);
    wxMemoryOutputStream output;
    if (!clean.SaveFile(output, wxBITMAP_TYPE_JPEG))
        throw std::runtime_error("Could not prepare the image attachment.");
    std::string bytes(output.GetSize(), '\0');
    output.CopyTo(bytes.data(), bytes.size());
    out_input = {"image/jpeg", to_utf8(wxBase64Encode(bytes.data(), bytes.size())), clean.GetWidth(), clean.GetHeight()};
    const double thumb_scale = std::min(double(thumb_w) / clean.GetWidth(), double(thumb_h) / clean.GetHeight());
    out_thumb = wxBitmap(clean.Scale(std::max(1, int(clean.GetWidth() * thumb_scale)),
                                     std::max(1, int(clean.GetHeight() * thumb_scale)), wxIMAGE_QUALITY_HIGH));
}

void AIPrintAssistantPanel::attach_image_bytes(const std::string& original, const wxString& label)
{
    if (m_images.size() >= AI::MAX_IMAGES)
        throw std::runtime_error("Attach at most four images.");
    AI::ImageInput input;
    wxBitmap       thumb;
    prepare_image_attachment(original, FromDIP(80), FromDIP(54), input, thumb);
    std::vector<AI::ImageInput> check = {input};
    AI::image_context(check);
    m_images.push_back(std::move(input));
    m_thumbnails.push_back(std::move(thumb));
    m_image_list->Append(label);
    m_image_list->SetSelection(int(m_images.size()) - 1);
    preview_image();
}

void AIPrintAssistantPanel::capture_3d_view()
{
    try {
        if (m_images.size() >= AI::MAX_IMAGES)
            throw std::runtime_error("Attach at most four images.");
        GLCanvas3D* canvas = m_plater ? m_plater->get_current_canvas3D(/*exclude_preview=*/false) : nullptr;
        wxWindow*   target = canvas ? static_cast<wxWindow*>(canvas->get_wxglcanvas()) : nullptr;
        if (target == nullptr)
            target = m_plater;
        if (target == nullptr)
            throw std::runtime_error("3D view is not available to capture.");
        Mcp::CapturedScreenshot shot;
        std::string             err;
        if (!Mcp::capture_window_png(target, 1568, shot, err))
            throw std::runtime_error(err.empty() ? "Failed to capture 3D view." : err);
        attach_image_bytes(shot.raw_png, _L("3D View") + ".png");
    } catch (const std::exception& error) {
        show_error(error);
    }
}

void AIPrintAssistantPanel::add_images()
{
    try {
        wxFileDialog dialog(this, _L("Attach screenshots or print photos"), wxEmptyString, wxEmptyString,
                            "PNG or JPEG images (*.png;*.jpg;*.jpeg)|*.png;*.jpg;*.jpeg", wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE);
        if (dialog.ShowModal() != wxID_OK)
            return;
        wxArrayString paths;
        dialog.GetPaths(paths);
        if (m_images.size() + paths.size() > AI::MAX_IMAGES)
            throw std::runtime_error("Attach at most four images.");
        std::vector<AI::ImageInput> attachments;
        std::vector<wxBitmap>       thumbnails;
        for (const auto& path : paths) {
            wxFile file(path);
            if (!file.IsOpened() || file.Length() <= 0 || file.Length() > 20 * 1024 * 1024)
                throw std::runtime_error("Choose PNG or JPEG files smaller than 20 MiB.");
            std::string original(size_t(file.Length()), '\0');
            if (file.Read(original.data(), original.size()) != original.size())
                throw std::runtime_error("Could not read the image file.");
            AI::ImageInput input;
            wxBitmap       thumb;
            prepare_image_attachment(original, FromDIP(80), FromDIP(54), input, thumb);
            attachments.push_back(std::move(input));
            thumbnails.push_back(std::move(thumb));
        }
        AI::image_context(attachments);
        for (size_t i = 0; i < attachments.size(); ++i) {
            m_images.push_back(std::move(attachments[i]));
            m_thumbnails.push_back(std::move(thumbnails[i]));
            m_image_list->Append(wxFileName(paths[i]).GetFullName());
        }
        m_image_list->SetSelection(int(m_images.size()) - 1);
        preview_image();

    } catch (const std::exception& error) {
        show_error(error);
    }
}

void AIPrintAssistantPanel::remove_image()
{
    const int index = m_image_list->GetSelection();
    if (index == wxNOT_FOUND)
        return;
    m_images.erase(m_images.begin() + index);
    m_thumbnails.erase(m_thumbnails.begin() + index);
    m_image_list->Delete(index);
    if (!m_images.empty())
        m_image_list->SetSelection(std::min(index, int(m_images.size()) - 1));
    preview_image();
}

void AIPrintAssistantPanel::preview_image()
{
    const int index = m_image_list->GetSelection();
    m_image_preview->SetBitmap(index == wxNOT_FOUND ? wxNullBitmap : m_thumbnails[size_t(index)]);
    m_remove_image->Enable(!busy() && index != wxNOT_FOUND);
    m_attachments->Show(!m_images.empty());
    m_add_images->Enable(!busy() && m_images.size() < AI::MAX_IMAGES);
    if (m_capture_view)
        m_capture_view->Enable(!busy() && m_images.size() < AI::MAX_IMAGES);
    m_composer->Layout();
    Layout();
}

} // namespace
wxWindow* create_ai_print_assistant(wxWindow* parent, Plater* plater, std::function<void()> close)
{
    return new AIPrintAssistantPanel(parent, plater, std::move(close));
}
void suspend_ai_print_assistant(wxWindow* panel) { static_cast<AIPrintAssistantPanel*>(panel)->suspend(); }
void update_ai_print_assistant_theme(wxWindow* panel)
{
    if (panel)
        static_cast<AIPrintAssistantPanel*>(panel)->update_theme();
}
} // namespace Slic3r::GUI
