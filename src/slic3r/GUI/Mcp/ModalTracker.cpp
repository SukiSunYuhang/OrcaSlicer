#include "ModalTracker.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/system/error_code.hpp>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/html/htmlwin.h>
#include <wx/msgdlg.h>
#include <wx/popupwin.h>
#include <wx/radiobut.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/textentry.h>
#include <wx/thread.h>
#include <wx/toplevel.h>
#include <wx/window.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <tuple>
#include <typeinfo>

#ifdef _WIN32
#include <windows.h>
#include <commctrl.h>
#ifndef TDM_CLICK_BUTTON
#define TDM_CLICK_BUTTON (WM_USER + 102)
#endif
#endif

#ifndef _MSC_VER
#include <cxxabi.h>
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

using Slic3r::Automation::ToolFailure;
using nlohmann::json;

namespace {

constexpr std::size_t kMaxMessage = 2000;

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::string normalize_label(const wxString& label)
{
    wxString l = wxStripMenuCodes(label);
    l.Trim().Trim(false);
    return lower(into_u8(l));
}

bool is_button(const wxWindow* w)
{
    return dynamic_cast<const wxButton*>(w) != nullptr || dynamic_cast<const ::Button*>(w) != nullptr;
}

void fit_message(std::string& s)
{
    if (s.size() > kMaxMessage) {
        std::size_t cut = kMaxMessage;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
            --cut;
        s = s.substr(0, cut) + "...";
    }
    while (!s.empty() && (s.back() == '\n' || s.back() == ' '))
        s.pop_back();
}

std::string class_name(const wxWindow* window)
{
    if (window == nullptr)
        return {};
    const char* raw = typeid(*window).name();
#ifndef _MSC_VER
    int   status    = 0;
    char* demangled = abi::__cxa_demangle(raw, nullptr, nullptr, &status);
    std::string out = status == 0 && demangled != nullptr ? demangled : raw;
    std::free(demangled);
    return out;
#else
    std::string out = raw;
    for (const char* prefix : {"class ", "struct "}) {
        if (out.rfind(prefix, 0) == 0)
            out.erase(0, std::char_traits<char>::length(prefix));
    }
    return out;
#endif
}

bool enabled_in_dialog(const wxWindow* w)
{
    for (; w != nullptr && dynamic_cast<const wxTopLevelWindow*>(w) == nullptr; w = w->GetParent()) {
        if (!w->IsThisEnabled())
            return false;
    }
    return true;
}

void own_text(wxWindow* w, std::string& text)
{
    for (wxWindow* child : w->GetChildren()) {
        if (!child->IsShown() || dynamic_cast<wxTopLevelWindow*>(child) != nullptr || dynamic_cast<wxPopupWindow*>(child) != nullptr)
            continue;
        if (auto* html = dynamic_cast<wxHtmlWindow*>(child)) {
            text += into_u8(html->ToText()) + "\n";
            continue;
        }
        if (is_button(child))
            continue;
        if (auto* label = dynamic_cast<wxStaticText*>(child)) {
            const wxString t = label->GetLabel();
            if (!t.empty())
                text += into_u8(t) + "\n";
        }
        own_text(child, text);
    }
}

void collect_dialog_contents(wxWindow* w, std::string& msg, std::string& own, json& buttons)
{
    for (wxWindow* child : w->GetChildren()) {
        if (!child->IsShown() || dynamic_cast<wxTopLevelWindow*>(child) != nullptr || dynamic_cast<wxPopupWindow*>(child) != nullptr)
            continue;

        if (is_button(child)) {
            wxString shown = wxStripMenuCodes(child->GetLabel());
            shown.Trim().Trim(false);
            json btn{{"id", child->GetId()}, {"label", into_u8(shown)}};
            if (!enabled_in_dialog(child))
                btn["enabled"] = false;
            buttons.push_back(std::move(btn));
            continue;
        }

        if (auto* html = dynamic_cast<wxHtmlWindow*>(child)) {
            const std::string t = into_u8(html->ToText());
            if (!t.empty()) {
                msg += t + "\n";
                own += t + "\n";
            }
            continue;
        }

        if (auto* label = dynamic_cast<wxStaticText*>(child)) {
            const std::string t = into_u8(label->GetLabel());
            if (!t.empty()) {
                msg += t + "\n";
                own += t + "\n";
            }
        } else if (auto* cb = dynamic_cast<wxCheckBox*>(child)) {
            const char* mark = cb->Is3State() && cb->Get3StateValue() == wxCHK_UNDETERMINED ? "[-]" : (cb->GetValue() ? "[x]" : "[ ]");
            msg += std::string(mark) + " " + into_u8(wxStripMenuCodes(cb->GetLabel())) + "\n";
        } else if (auto* rb = dynamic_cast<wxRadioButton*>(child)) {
            msg += std::string(rb->GetValue() ? "(*)" : "( )") + " " + into_u8(wxStripMenuCodes(rb->GetLabel())) + "\n";
        } else if (auto* ch = dynamic_cast<wxChoice*>(child)) {
            msg += "[" + into_u8(ch->GetStringSelection()) + "]\n";
        } else if (auto* combo = dynamic_cast<wxComboBox*>(child)) {
            msg += "[" + into_u8(combo->GetValue()) + "]\n";
        } else if (auto* entry = dynamic_cast<wxTextEntry*>(child)) {
            const bool secret = child->HasFlag(wxTE_PASSWORD);
            msg += "[" + (secret ? std::string("******") : into_u8(entry->GetValue())) + "]\n";
        }

        collect_dialog_contents(child, msg, own, buttons);
    }
}

bool is_picker(wxDialog* dialog)
{
    return dynamic_cast<wxFileDialogBase*>(dialog) != nullptr || dynamic_cast<wxDirDialogBase*>(dialog) != nullptr;
}

wxString shown_label(int id, const wxString& label)
{
    (void) id;
    return wxStripMenuCodes(label);
}

bool box_answers(wxDialog* dialog, int id)
{
    const auto* box = dynamic_cast<wxMessageDialogBase*>(dialog);
    if (box == nullptr)
        return true;
    const long style = box->GetMessageDialogStyle();
    if (style & wxYES_NO) {
        if (id == wxID_YES || id == wxID_NO)
            return true;
    } else if (id == wxID_OK) {
        return true;
    }
    return id == wxID_CANCEL && (style & wxCANCEL) != 0;
}

bool has_box_button(wxDialog* dialog, int id)
{
    const json buttons = message_box_buttons(dialog);
    return std::any_of(buttons.begin(), buttons.end(), [id](const json& b) { return b["id"].get<int>() == id; });
}

#ifdef _WIN32
bool is_box_window(HWND hwnd, const std::wstring& title)
{
    wchar_t cls[16];
    if (!IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd) || GetClassNameW(hwnd, cls, 16) == 0 || std::wcscmp(cls, L"#32770") != 0)
        return false;
    std::wstring text(std::size_t(GetWindowTextLengthW(hwnd)) + 1, L'\0');
    text.resize(std::size_t(std::max(0, GetWindowTextW(hwnd, text.data(), int(text.size())))));
    return text == title;
}

HWND shown_box(const wxMessageDialogBase& box)
{
    struct Search
    {
        std::wstring title;
        HWND         found = nullptr;
    } search{box.GetTitle().ToStdWstring()};
    if (HWND active = GetActiveWindow(); active != nullptr && is_box_window(active, search.title))
        return active;
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto& s = *reinterpret_cast<Search*>(param);
            if (!is_box_window(hwnd, s.title))
                return TRUE;
            s.found = hwnd;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.found;
}
#endif

bool press_message_box(wxDialog* dialog, int id)
{
    if (!has_box_button(dialog, id))
        return false;
#ifdef _WIN32
    const auto& box  = dynamic_cast<const wxMessageDialogBase&>(*dialog);
    const HWND  hwnd = shown_box(box);
    if (hwnd == nullptr)
        return false;
    int win = id == wxID_YES ? IDYES : id == wxID_NO ? IDNO : id == wxID_CANCEL ? IDCANCEL : IDOK;
    if (HWND button = GetDlgItem(hwnd, win))
        return PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(win, BN_CLICKED), reinterpret_cast<LPARAM>(button)) != 0;
    if (id == wxID_OK && (box.GetMessageDialogStyle() & (wxYES_NO | wxCANCEL)) == 0)
        win = IDCANCEL;
    return PostMessageW(hwnd, TDM_CLICK_BUTTON, WPARAM(win), 0) != 0;
#else
    (void) dialog;
    (void) id;
    return false;
#endif
}

struct FoundButton
{
    wxWindow* button = nullptr;
    bool      shown  = false;
};

FoundButton find_button(wxDialog* dialog, int id)
{
    FoundButton                          found;
    std::function<void(wxWindow*, bool)> find = [&](wxWindow* w, bool shown) {
        for (wxWindow* child : w->GetChildren()) {
            if (found.shown || dynamic_cast<wxTopLevelWindow*>(child) != nullptr || dynamic_cast<wxPopupWindow*>(child) != nullptr)
                continue;
            const bool here = shown && child->IsShown();
            if (child->GetId() == id && (is_button(child) || class_name(child).find("Button") != std::string::npos)) {
                if (here || found.button == nullptr)
                    found = {child, here};
            } else {
                find(child, here);
            }
        }
    };
    find(dialog, true);
    return found;
}

json undescribed(wxDialog* dialog)
{
    return json{{"title", dialog ? into_u8(dialog->GetTitle()) : std::string{}},
                {"class", class_name(dialog)},
                {"native", dialog ? is_native_dialog(dialog) : false},
                {"message", ""},
                {"buttons", json::array()}};
}

int answer_picker(wxDialog* dialog, const AutoAnswerRule& rule, std::string& why)
{
    auto* files   = dynamic_cast<wxFileDialogBase*>(dialog);
    auto* folders = dynamic_cast<wxDirDialogBase*>(dialog);
    if (files != nullptr ? files->HasFdFlag(wxFD_MULTIPLE) : folders->HasFlag(wxDD_MULTIPLE)) {
        why = "multi-select pickers take no path";
        return wxID_CANCEL;
    }
    const boost::filesystem::path path(boost::nowide::widen(rule.path));
    boost::system::error_code     ec;
    if (files != nullptr && files->HasFdFlag(wxFD_SAVE)) {
        if (path.filename().empty() || boost::filesystem::is_directory(path, ec)) {
            why = "path names a directory, not a file: " + rule.path;
            return wxID_CANCEL;
        }
        if (!boost::filesystem::is_directory(path.parent_path(), ec)) {
            why = "directory does not exist: " + path.parent_path().string();
            return wxID_CANCEL;
        }
        if (boost::filesystem::exists(path, ec) && !rule.overwrite) {
            why = "file exists (pass overwrite: true to replace it): " + rule.path;
            return wxID_CANCEL;
        }
    } else if (files != nullptr ? !boost::filesystem::is_regular_file(path, ec) : !boost::filesystem::is_directory(path, ec)) {
        why = (files != nullptr ? "file not found: " : "folder not found: ") + rule.path;
        return wxID_CANCEL;
    }
    const wxString chosen = wxString::FromUTF8(rule.path.c_str());
    if (files != nullptr)
        files->SetPath(chosen);
    else
        folders->SetPath(chosen);
    return wxID_OK;
}

int native_dialog_button(wxDialog* dialog, const std::string& button)
{
    const int id = resolve_dialog_button(dialog, button);
    return id != wxID_NONE && has_dialog_button(dialog, id) ? id : int(wxID_NONE);
}

} // namespace

bool is_native_dialog(wxDialog* dialog)
{
    return dynamic_cast<wxMessageDialogBase*>(dialog) != nullptr || dynamic_cast<wxFileDialogBase*>(dialog) != nullptr ||
           dynamic_cast<wxDirDialogBase*>(dialog) != nullptr;
}

json message_box_buttons(wxDialog* dialog)
{
    json out = json::array();
#if defined(_WIN32) || defined(__WXGTK__)
    const auto* box = dynamic_cast<wxMessageDialogBase*>(dialog);
    if (box == nullptr)
        return out;
    auto add = [&out](int id, const wxString& label) { out.push_back({{"id", id}, {"label", into_u8(shown_label(id, label))}}); };
    const long style = box->GetMessageDialogStyle();
    if (style & wxYES_NO) {
        add(wxID_YES, box->GetYesLabel());
        add(wxID_NO, box->GetNoLabel());
    } else {
        add(wxID_OK, box->GetOKLabel());
    }
    if (style & wxCANCEL)
        add(wxID_CANCEL, box->GetCancelLabel());
#else
    (void) dialog;
#endif
    return out;
}

json describe_dialog(wxDialog* dialog, std::string* text)
{
    if (dialog == nullptr)
        return undescribed(nullptr);
    json        out{{"title", into_u8(dialog->GetTitle())}, {"class", class_name(dialog)}, {"native", is_native_dialog(dialog)}};
    std::string message;
    std::string own;
    json        buttons = json::array();
    if (auto* md = dynamic_cast<wxMessageDialogBase*>(dialog)) {
        message = into_u8(md->GetMessage());
        if (!md->GetExtendedMessage().empty())
            message += "\n" + into_u8(md->GetExtendedMessage());
        buttons = message_box_buttons(dialog);
        own     = message;
    } else if (auto* fd = dynamic_cast<wxFileDialogBase*>(dialog)) {
        message = own = into_u8(fd->GetMessage());
    } else if (auto* dd = dynamic_cast<wxDirDialogBase*>(dialog)) {
        message = own = into_u8(dd->GetMessage());
    } else {
        collect_dialog_contents(dialog, message, own, buttons);
    }
    fit_message(message);
    out["message"] = message;
    out["buttons"] = std::move(buttons);
    if (text != nullptr) {
        fit_message(own);
        *text = std::move(own);
    }
    return out;
}

int dialog_button_by_label(wxDialog* dialog, const std::string& label)
{
    if (dialog == nullptr)
        return wxID_NONE;
    const std::string name = lower(label);
    if (dynamic_cast<wxMessageDialogBase*>(dialog) != nullptr) {
        for (const json& b : message_box_buttons(dialog)) {
            if (normalize_label(from_u8(b["label"].get<std::string>())) == name)
                return b["id"].get<int>();
        }
        return wxID_NONE;
    }
    if (is_native_dialog(dialog))
        return wxID_NONE;
    int                            found = wxID_NONE;
    std::function<void(wxWindow*)> find  = [&](wxWindow* w) {
        for (wxWindow* child : w->GetChildren()) {
            if (found != wxID_NONE || !child->IsShown() || dynamic_cast<wxTopLevelWindow*>(child) != nullptr ||
                dynamic_cast<wxPopupWindow*>(child) != nullptr)
                continue;
            if (is_button(child)) {
                wxString shown = wxStripMenuCodes(child->GetLabel());
                shown.Trim().Trim(false);
                if (!shown.empty() && lower(into_u8(shown)) == name)
                    found = child->GetId();
                continue;
            }
            if (dynamic_cast<wxHtmlWindow*>(child) == nullptr)
                find(child);
        }
    };
    find(dialog);
    return found;
}

int standard_dialog_button(const std::string& button)
{
    const std::string name = lower(button);
    static const std::pair<const char*, int> standard[] = {
        {"yes", wxID_YES},
        {"no", wxID_NO},
        {"ok", wxID_OK},
        {"cancel", wxID_CANCEL},
        {"close", wxID_CLOSE},
        {"apply", wxID_APPLY},
    };
    for (const auto& [key, id] : standard) {
        if (name == key)
            return id;
    }
    if (!name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c) || c == '-'; }))
        return std::atoi(name.c_str());
    return wxID_NONE;
}

int resolve_dialog_button(wxDialog* dialog, const std::string& button)
{
    if (const int id = dialog_button_by_label(dialog, button); id != wxID_NONE)
        return id;
    return standard_dialog_button(button);
}

bool has_dialog_button(wxDialog* dialog, int id)
{
    if (dynamic_cast<wxMessageDialogBase*>(dialog) != nullptr)
        return has_box_button(dialog, id);
    if (dialog == nullptr)
        return false;
    const FoundButton found = find_button(dialog, id);
    return found.shown && enabled_in_dialog(found.button);
}

std::optional<DialogPress> refused_press(wxDialog* dialog, int id)
{
    if (dialog == nullptr || is_native_dialog(dialog))
        return std::nullopt;
    const FoundButton found = find_button(dialog, id);
    if (found.button == nullptr)
        return std::nullopt;
    if (found.shown)
        return enabled_in_dialog(found.button) ? std::nullopt : std::optional<DialogPress>(DialogPress::Disabled);
    return id == wxID_CANCEL || id == wxID_CLOSE ? std::nullopt : std::optional<DialogPress>(DialogPress::Hidden);
}

DialogPress press_dialog_button(wxDialog* dialog, int id)
{
    if (dynamic_cast<wxMessageDialogBase*>(dialog) != nullptr)
        return press_message_box(dialog, id) ? DialogPress::Pressed : DialogPress::Failed;
    if (const std::optional<DialogPress> refused = refused_press(dialog, id))
        return *refused;
    const FoundButton found = find_button(dialog, id);
    if (!found.shown) {
        dialog->EndModal(id);
        return DialogPress::Ended;
    }
    wxCommandEvent evt(wxEVT_BUTTON, id);
    evt.SetEventObject(found.button);
    found.button->GetEventHandler()->ProcessEvent(evt);
    return DialogPress::Pressed;
}

AutoAnswerRule make_rule(const std::string& pattern, const std::string& button, const std::string& path, bool overwrite)
{
    AutoAnswerRule rule;
    rule.pattern   = pattern;
    rule.button    = button;
    rule.path      = path;
    rule.overwrite = overwrite;
    try {
        rule.compiled = std::regex(pattern, std::regex::ECMAScript | std::regex::icase);
    } catch (const std::regex_error& e) {
        throw ToolFailure("Invalid pattern \"" + pattern + "\": " + e.what());
    }
    if (!path.empty() && !boost::filesystem::path(boost::nowide::widen(path)).is_absolute())
        throw ToolFailure("A rule's path must be absolute: " + path);
    if (!path.empty() && lower(button) != "ok")
        throw ToolFailure("A rule with a path takes button \"ok\", not \"" + button + "\"");
    return rule;
}

bool rule_matches(const AutoAnswerRule& rule, const std::string& title, const std::string& message, const std::string& text)
{
    return std::regex_search(title + "\n" + message, rule.compiled) || std::regex_search(title + "\n" + text, rule.compiled) ||
           (text.empty() && std::regex_search(title, rule.compiled));
}

ModalTracker::ModalTracker()
{
    Register();
    if (wxIsMainThread()) {
        for (wxWindow* w : wxTopLevelWindows) {
            if (auto* d = dynamic_cast<wxDialog*>(w); d != nullptr && d->IsModal() && d->IsShown())
                push(d);
        }
        publish();
    }
}

ModalTracker::~ModalTracker()
{
    Unregister();
}

void ModalTracker::push(wxDialog* dialog)
{
    m_stack.push_back(dialog);
    m_serials.push_back(++m_last_serial);
}

std::uint64_t ModalTracker::serial(const wxDialog* dialog) const
{
    const auto it = std::find(m_stack.begin(), m_stack.end(), dialog);
    return it == m_stack.end() ? 0 : m_serials[std::size_t(it - m_stack.begin())];
}

bool ModalTracker::is_open(std::uint64_t serial) const
{
    return serial != 0 && std::find(m_serials.begin(), m_serials.end(), serial) != m_serials.end();
}

int ModalTracker::push_rules(std::vector<AutoAnswerRule> rules, bool paused)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const int                   layer = m_next_layer++;
    m_layers.emplace_back(layer, std::move(rules));
    if (paused)
        m_paused_layers.insert(layer);
    return layer;
}

void ModalTracker::pop_rules(int layer)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_layers.erase(std::remove_if(m_layers.begin(), m_layers.end(), [layer](const auto& l) { return l.first == layer; }), m_layers.end());
    m_paused_layers.erase(layer);
}

void ModalTracker::set_paused(int layer, bool paused)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!paused)
        m_paused_layers.erase(layer);
    else if (std::any_of(m_layers.begin(), m_layers.end(), [layer](const auto& l) { return l.first == layer; }))
        m_paused_layers.insert(layer);
}

json ModalTracker::rules_json() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json                        out = json::array();
    for (const auto& [layer, rules] : m_layers) {
        for (const AutoAnswerRule& r : rules) {
            json rule{{"layer", layer}, {"match", r.pattern}, {"button", r.button}, {"uses", r.uses}};
            if (!r.path.empty()) {
                rule["path"]      = r.path;
                rule["overwrite"] = r.overwrite;
            }
            if (m_paused_layers.count(layer) != 0)
                rule["paused"] = true;
            out.push_back(std::move(rule));
        }
    }
    return out;
}

bool ModalTracker::rule_in_force(int layer, const std::string& pattern, const std::string& button) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& [id, rules] : m_layers) {
        if ((layer == 0 || id == layer) && m_paused_layers.count(id) == 0) {
            for (const AutoAnswerRule& r : rules) {
                if (r.path.empty() && r.pattern == pattern && r.button == button)
                    return true;
            }
        }
    }
    return false;
}

void ModalTracker::count_use(int layer, const std::string& pattern, const std::string& button, const std::string& title,
                             const std::string& message)
{
    int used = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [id, rules] : m_layers) {
            if (used == 0 && (layer == 0 || id == layer)) {
                for (AutoAnswerRule& r : rules) {
                    if (r.path.empty() && r.pattern == pattern && r.button == button) {
                        ++r.uses;
                        used = id;
                        break;
                    }
                }
            }
        }
    }
    if (used != 0 && m_on_answered)
        m_on_answered(used, title, message, pattern, button);
}

json ModalTracker::snapshot()
{
    if (wxIsMainThread()) {
        try {
            publish();
        } catch (...) {
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_snapshot;
}

bool ModalTracker::any_open() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_snapshot.empty();
}

void ModalTracker::publish()
{
    json snap = json::array();
    for (wxDialog* d : m_stack) {
        try {
            snap.push_back(describe_dialog(d));
        } catch (...) {
            snap.push_back(undescribed(d));
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot = std::move(snap);
}

int ModalTracker::Enter(wxDialog* dialog)
{
    try {
        std::string text;
        json        info;
        try {
            info = describe_dialog(dialog, &text);
        } catch (...) {
            info = undescribed(dialog);
            text.clear();
        }
        const std::string title   = info["title"].get<std::string>();
        const std::string message = info["message"].get<std::string>();
        const bool        native  = is_native_dialog(dialog);
        const bool        picker  = is_picker(dialog);

        std::optional<std::tuple<int, std::string, std::string>> wx_rule, used;
        const int                                                answer = [&] {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto layer = m_layers.rbegin(); layer != m_layers.rend(); ++layer) {
                if (m_paused_layers.count(layer->first) != 0)
                    continue;
                for (AutoAnswerRule& rule : layer->second) {
                    if (rule_matches(rule, title, message, text)) {
                        if (!rule.path.empty()) {
                            if (!picker)
                                continue;
                            std::string why;
                            const int   id = answer_picker(dialog, rule, why);
                            ++rule.uses;
                            used.emplace(layer->first, rule.pattern, rule.button);
                            if (why.empty()) {
                                BOOST_LOG_TRIVIAL(info) << "MCP: auto-answered picker \"" << message << "\" with path \"" << rule.path
                                                        << "\" (rule \"" << rule.pattern << "\")";
                            } else {
                                BOOST_LOG_TRIVIAL(warning) << "MCP: auto-answered picker \"" << message << "\" with cancel (rule \""
                                                           << rule.pattern << "\"): " << why;
                            }
                            return id;
                        }
                        const int id = resolve_dialog_button(dialog, rule.button);
                        if (id != wxID_NONE && (id == wxID_CANCEL || !picker) && box_answers(dialog, id)) {
                            if (native) {
                                ++rule.uses;
                                used.emplace(layer->first, rule.pattern, rule.button);
                                BOOST_LOG_TRIVIAL(info) << "MCP: auto-answered dialog \"" << title << "\" with " << rule.button
                                                        << " (rule \"" << rule.pattern << "\")";
                            } else {
                                wx_rule.emplace(layer->first, rule.pattern, rule.button);
                            }
                            return id;
                        }
                    }
                }
            }
            return int(wxID_NONE);
        }();
        if (used && m_on_answered) {
            const auto& [layer, pattern, button] = *used;
            m_on_answered(layer, title, message, pattern, button);
        }
        if (answer != wxID_NONE && native)
            return answer;

        push(dialog);
        try {
            publish();
        } catch (...) {
        }

        if (wx_rule) {
            dialog->CallAfter([this, dialog, answer, title, message, rule = *wx_rule] {
                const auto& [layer, pattern, button] = rule;
                if (top() != dialog || !rule_in_force(layer, pattern, button))
                    return;
                const DialogPress press = press_dialog_button(dialog, answer);
                if (press == DialogPress::Disabled || press == DialogPress::Hidden) {
                    BOOST_LOG_TRIVIAL(info) << "MCP: auto-answer rule \"" << pattern << "\" for dialog \"" << title << "\": its "
                                            << button << " button is " << (press == DialogPress::Hidden ? "not shown" : "disabled")
                                            << "; the dialog stays open";
                    return;
                }
                count_use(layer, pattern, button, title, message);
                BOOST_LOG_TRIVIAL(info) << "MCP: auto-answered dialog \"" << title << "\" with " << button << " (rule \"" << pattern
                                        << "\")";
            });
        }
    } catch (...) {
    }
    return wxID_NONE;
}

void ModalTracker::Exit(wxDialog* dialog)
{
    try {
        for (std::size_t i = m_stack.size(); i-- > 0;) {
            if (m_stack[i] == dialog) {
                m_stack.erase(m_stack.begin() + std::ptrdiff_t(i));
                m_serials.erase(m_serials.begin() + std::ptrdiff_t(i));
            }
        }
        publish();
    } catch (...) {
    }
}

}}} // namespace Slic3r::GUI::Mcp
