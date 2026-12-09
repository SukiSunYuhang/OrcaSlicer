#include "UiInspector.hpp"

#include "slic3r/GUI/GUI.hpp"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/radiobut.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/tglbtn.h>
#include <wx/window.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

std::string lower_ascii_ui(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string widget_class(const wxWindow* w)
{
    if (w == nullptr || w->GetClassInfo() == nullptr)
        return "wxWindow";
    return into_u8(wxString(w->GetClassInfo()->GetClassName()));
}

std::string widget_value(const wxWindow* w)
{
    if (const auto* tc = dynamic_cast<const wxTextCtrl*>(w))
        return into_u8(tc->GetValue());
    if (const auto* cb = dynamic_cast<const wxCheckBox*>(w))
        return cb->GetValue() ? "true" : "false";
    if (const auto* rb = dynamic_cast<const wxRadioButton*>(w))
        return rb->GetValue() ? "true" : "false";
    if (const auto* tb = dynamic_cast<const wxToggleButton*>(w))
        return tb->GetValue() ? "true" : "false";
    if (const auto* ch = dynamic_cast<const wxChoice*>(w))
        return into_u8(ch->GetStringSelection());
    if (const auto* combo = dynamic_cast<const wxComboBox*>(w))
        return into_u8(combo->GetValue());
    if (const auto* sc = dynamic_cast<const wxSpinCtrl*>(w))
        return std::to_string(sc->GetValue());
    if (const auto* scd = dynamic_cast<const wxSpinCtrlDouble*>(w))
        return std::to_string(scd->GetValue());
    if (const auto* sl = dynamic_cast<const wxSlider*>(w))
        return std::to_string(sl->GetValue());
    if (const auto* st = dynamic_cast<const wxStaticText*>(w))
        return into_u8(st->GetLabel());
    return {};
}

template <typename Fn>
void walk_widgets(wxWindow* win, const std::string& prefix, bool include_hidden, Fn&& fn)
{
    if (win == nullptr)
        return;
    if (!include_hidden && !win->IsShown())
        return;

    const wxWindowList& children = win->GetChildren();
    std::map<std::string, int> class_counts;
    for (wxWindowList::const_iterator it = children.begin(); it != children.end(); ++it) {
        wxWindow* child = *it;
        if (child == nullptr)
            continue;
        if (!include_hidden && !child->IsShown())
            continue;
        const std::string cls = widget_class(child);
        const int         idx = class_counts[cls]++;
        const std::string loc = prefix.empty() ? (cls + "[" + std::to_string(idx) + "]")
                                               : (prefix + "/" + cls + "[" + std::to_string(idx) + "]");
        fn(child, loc, cls);
        walk_widgets(child, loc, include_hidden, fn);
    }
}

void fire_wx_event(wxWindow* target, wxEventType type, int int_val = 0, const wxString& str_val = {})
{
    if (target == nullptr)
        return;
    wxCommandEvent ev(type, target->GetId());
    ev.SetEventObject(target);
    ev.SetInt(int_val);
    if (!str_val.empty())
        ev.SetString(str_val);
    target->GetEventHandler()->ProcessEvent(ev);
}

} // namespace

nlohmann::json inspect_widget_tree(wxWindow* root, const std::string& query, bool include_hidden, std::size_t max_nodes)
{
    nlohmann::json    nodes = nlohmann::json::array();
    const std::string q_low = lower_ascii_ui(query);

    auto append_node = [&](wxWindow* w, const std::string& loc, const std::string& cls) {
        if (nodes.size() >= max_nodes)
            return;
        const std::string label = into_u8(w->GetLabel());
        const std::string name  = into_u8(w->GetName());
        const std::string val   = widget_value(w);
        if (!q_low.empty()) {
            if (lower_ascii_ui(loc).find(q_low) == std::string::npos && lower_ascii_ui(label).find(q_low) == std::string::npos &&
                lower_ascii_ui(name).find(q_low) == std::string::npos && lower_ascii_ui(val).find(q_low) == std::string::npos) {
                return;
            }
        }
        const wxRect rc = w->GetScreenRect();
        nodes.push_back(nlohmann::json{
            {"locator", loc},
            {"class", cls},
            {"id", w->GetId()},
            {"name", name},
            {"label", label},
            {"value", val},
            {"enabled", w->IsEnabled()},
            {"shown", w->IsShown()},
            {"rect", {{"x", rc.x}, {"y", rc.y}, {"width", rc.width}, {"height", rc.height}}},
        });
    };

    if (root != nullptr) {
        append_node(root, widget_class(root) + "[0]", widget_class(root));
        walk_widgets(root, widget_class(root) + "[0]", include_hidden, append_node);
    }
    return nodes;
}

WidgetMatch find_widget(wxWindow* root, const std::string& locator, const std::string& label_query)
{
    WidgetMatch match;
    if (root == nullptr)
        return match;

    const std::string want_lbl = lower_ascii_ui(label_query);
    walk_widgets(root, widget_class(root) + "[0]", /*include_hidden=*/true, [&](wxWindow* w, const std::string& loc, const std::string& cls) {
        if (match.window != nullptr)
            return;
        if (!locator.empty()) {
            if (loc == locator) {
                match.window  = w;
                match.locator = loc;
                match.cls     = cls;
                match.label   = into_u8(w->GetLabel());
            }
            return;
        }
        if (!want_lbl.empty() && w->IsShown()) {
            const std::string lbl  = into_u8(w->GetLabel());
            const std::string name = into_u8(w->GetName());
            if (lower_ascii_ui(lbl) == want_lbl || lower_ascii_ui(name) == want_lbl ||
                lower_ascii_ui(lbl).find(want_lbl) != std::string::npos) {
                match.window  = w;
                match.locator = loc;
                match.cls     = cls;
                match.label   = lbl;
            }
        }
    });
    return match;
}

bool trigger_widget_click(wxWindow* win, std::string& error_out)
{
    if (win == nullptr) {
        error_out = "Target widget is null";
        return false;
    }
    if (!win->IsShown()) {
        error_out = "Target widget is hidden";
        return false;
    }
    if (!win->IsEnabled()) {
        error_out = "Target widget is disabled";
        return false;
    }

    if (auto* btn = dynamic_cast<wxButton*>(win)) {
        fire_wx_event(btn, wxEVT_BUTTON);
        return true;
    }
    if (auto* tb = dynamic_cast<wxToggleButton*>(win)) {
        const bool next = !tb->GetValue();
        tb->SetValue(next);
        fire_wx_event(tb, wxEVT_TOGGLEBUTTON, next ? 1 : 0);
        return true;
    }
    if (auto* cb = dynamic_cast<wxCheckBox*>(win)) {
        const bool next = !cb->GetValue();
        cb->SetValue(next);
        fire_wx_event(cb, wxEVT_CHECKBOX, next ? 1 : 0);
        return true;
    }
    if (auto* rb = dynamic_cast<wxRadioButton*>(win)) {
        rb->SetValue(true);
        fire_wx_event(rb, wxEVT_RADIOBUTTON, 1);
        return true;
    }

    win->SetFocus();
    fire_wx_event(win, wxEVT_BUTTON);
    return true;
}

bool apply_widget_value(wxWindow* win, const nlohmann::json& value, std::string& applied_summary, std::string& error_out)
{
    if (win == nullptr) {
        error_out = "Target widget is null";
        return false;
    }
    if (!win->IsShown() || !win->IsEnabled()) {
        error_out = "Target widget is hidden or disabled";
        return false;
    }

    if (auto* tc = dynamic_cast<wxTextCtrl*>(win)) {
        const std::string str = value.is_string() ? value.get<std::string>() : value.dump();
        tc->SetValue(from_u8(str));
        fire_wx_event(tc, wxEVT_TEXT, 0, from_u8(str));
        applied_summary = str;
        return true;
    }
    if (auto* cb = dynamic_cast<wxCheckBox*>(win)) {
        if (!value.is_boolean()) {
            error_out = "wxCheckBox requires a boolean value";
            return false;
        }
        const bool v = value.get<bool>();
        cb->SetValue(v);
        fire_wx_event(cb, wxEVT_CHECKBOX, v ? 1 : 0);
        applied_summary = v ? "true" : "false";
        return true;
    }
    if (auto* ch = dynamic_cast<wxChoice*>(win)) {
        if (value.is_number_integer()) {
            const int idx = value.get<int>();
            if (idx < 0 || idx >= static_cast<int>(ch->GetCount())) {
                error_out = "Choice index out of range";
                return false;
            }
            ch->SetSelection(idx);
            fire_wx_event(ch, wxEVT_CHOICE, idx, ch->GetString(idx));
            applied_summary = into_u8(ch->GetString(idx));
            return true;
        }
        if (value.is_string()) {
            const int idx = ch->FindString(from_u8(value.get<std::string>()));
            if (idx == wxNOT_FOUND) {
                error_out = "Choice string not found";
                return false;
            }
            ch->SetSelection(idx);
            fire_wx_event(ch, wxEVT_CHOICE, idx, ch->GetString(idx));
            applied_summary = into_u8(ch->GetString(idx));
            return true;
        }
        error_out = "wxChoice requires an integer index or string label";
        return false;
    }
    if (auto* combo = dynamic_cast<wxComboBox*>(win)) {
        if (value.is_number_integer()) {
            const int idx = value.get<int>();
            if (idx < 0 || idx >= static_cast<int>(combo->GetCount())) {
                error_out = "ComboBox index out of range";
                return false;
            }
            combo->SetSelection(idx);
            fire_wx_event(combo, wxEVT_COMBOBOX, idx, combo->GetString(idx));
            applied_summary = into_u8(combo->GetString(idx));
            return true;
        }
        if (value.is_string()) {
            const wxString ws  = from_u8(value.get<std::string>());
            const int      idx = combo->FindString(ws);
            if (idx != wxNOT_FOUND) {
                combo->SetSelection(idx);
                fire_wx_event(combo, wxEVT_COMBOBOX, idx, ws);
            } else {
                combo->SetValue(ws);
                fire_wx_event(combo, wxEVT_TEXT, 0, ws);
            }
            applied_summary = value.get<std::string>();
            return true;
        }
        error_out = "wxComboBox requires a string or integer index";
        return false;
    }
    if (auto* sc = dynamic_cast<wxSpinCtrl*>(win)) {
        if (!value.is_number()) {
            error_out = "wxSpinCtrl requires a numeric value";
            return false;
        }
        const int v = value.get<int>();
        sc->SetValue(v);
        fire_wx_event(sc, wxEVT_SPINCTRL, v);
        applied_summary = std::to_string(sc->GetValue());
        return true;
    }
    if (auto* scd = dynamic_cast<wxSpinCtrlDouble*>(win)) {
        if (!value.is_number()) {
            error_out = "wxSpinCtrlDouble requires a numeric value";
            return false;
        }
        const double v = value.get<double>();
        scd->SetValue(v);
        fire_wx_event(scd, wxEVT_SPINCTRLDOUBLE);
        applied_summary = std::to_string(scd->GetValue());
        return true;
    }
    if (auto* sl = dynamic_cast<wxSlider*>(win)) {
        if (!value.is_number()) {
            error_out = "wxSlider requires a numeric value";
            return false;
        }
        const int v = value.get<int>();
        sl->SetValue(v);
        fire_wx_event(sl, wxEVT_SLIDER, v);
        applied_summary = std::to_string(sl->GetValue());
        return true;
    }

    error_out = "Unsupported widget class for value assignment: " + widget_class(win);
    return false;
}

}}} // namespace Slic3r::GUI::Mcp
