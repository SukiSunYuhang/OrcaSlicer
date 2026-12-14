#include "UiInspector.hpp"

#include "libslic3r/Model.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/menu.h>
#include <wx/radiobut.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/tglbtn.h>
#include <wx/toolbar.h>
#include <wx/webview.h>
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

namespace {

bool matches_query(const std::string& q_low, std::initializer_list<std::string> fields)
{
    if (q_low.empty())
        return true;
    for (const auto& f : fields) {
        if (lower_ascii_ui(f).find(q_low) != std::string::npos)
            return true;
    }
    return false;
}

std::string normalize_menu_label(wxString s)
{
    std::string u8 = into_u8(s);
    const auto  tab = u8.find('\t');
    if (tab != std::string::npos)
        u8.resize(tab);
    u8.erase(std::remove(u8.begin(), u8.end(), '&'), u8.end());
    return u8;
}

void collect_menu_items(wxMenu* menu, const std::string& prefix, const std::string& q_low, std::size_t max_nodes, nlohmann::json& out)
{
    if (menu == nullptr || out.size() >= max_nodes)
        return;
    for (wxMenuItem* item : menu->GetMenuItems()) {
        if (item == nullptr || out.size() >= max_nodes)
            break;
        if (item->IsSeparator())
            continue;
        const std::string label     = normalize_menu_label(item->GetItemLabelText());
        const std::string full_path = prefix.empty() ? label : (prefix + " > " + label);
        if (item->IsSubMenu()) {
            collect_menu_items(item->GetSubMenu(), full_path, q_low, max_nodes, out);
            continue;
        }
        if (matches_query(q_low, {full_path, label, std::to_string(item->GetId())})) {
            out.push_back(nlohmann::json{
                {"target", "menu"},
                {"locator", "menu:" + full_path},
                {"path", full_path},
                {"label", label},
                {"id", item->GetId()},
                {"enabled", item->IsEnabled()},
                {"checkable", item->IsCheckable()},
                {"checked", item->IsCheckable() ? item->IsChecked() : false},
            });
        }
    }
}

wxMenuItem* search_menu_recursive(wxMenu* menu, const std::string& prefix, const std::string& target_low, std::optional<int> id,
                                  std::string& matched_path)
{
    if (menu == nullptr)
        return nullptr;
    for (wxMenuItem* item : menu->GetMenuItems()) {
        if (item == nullptr || item->IsSeparator())
            continue;
        const std::string label     = normalize_menu_label(item->GetItemLabelText());
        const std::string full_path = prefix.empty() ? label : (prefix + " > " + label);
        if (item->IsSubMenu()) {
            if (wxMenuItem* sub = search_menu_recursive(item->GetSubMenu(), full_path, target_low, id, matched_path))
                return sub;
            continue;
        }
        if (id.has_value() && item->GetId() == *id) {
            matched_path = full_path;
            return item;
        }
        if (!target_low.empty()) {
            std::string slash_path = full_path;
            std::string spaced;
            for (std::size_t i = 0; i < slash_path.size(); ++i) {
                if (i + 3 <= slash_path.size() && slash_path.compare(i, 3, " > ") == 0) {
                    spaced.push_back('/');
                    i += 2;
                } else {
                    spaced.push_back(slash_path[i]);
                }
            }
            if (lower_ascii_ui(full_path) == target_low || lower_ascii_ui(spaced) == target_low ||
                lower_ascii_ui(label) == target_low) {
                matched_path = full_path;
                return item;
            }
        }
    }
    return nullptr;
}

} // namespace

std::vector<WebViewEntry> enumerate_webviews(wxWindow* root, bool include_hidden)
{
    std::vector<WebViewEntry> out;
    std::vector<wxWindow*>    roots;
    if (root != nullptr) {
        roots.push_back(root);
    } else {
        for (wxWindowList::const_iterator it = wxTopLevelWindows.begin(); it != wxTopLevelWindows.end(); ++it) {
            if (*it != nullptr)
                roots.push_back(*it);
        }
    }

    for (wxWindow* r : roots) {
        walk_widgets(r, widget_class(r) + "[0]", /*include_hidden=*/true, [&](wxWindow* w, const std::string&, const std::string&) {
            if (auto* web = dynamic_cast<wxWebView*>(w)) {
                if (!include_hidden && !web->IsShownOnScreen())
                    return;
                const wxRect rc = web->GetScreenRect();
                WebViewEntry e;
                e.index  = out.size();
                e.view   = web;
                e.id     = web->GetId();
                e.name   = into_u8(web->GetName());
                e.title  = into_u8(web->GetCurrentTitle());
                e.url    = into_u8(web->GetCurrentURL());
                e.shown  = web->IsShownOnScreen();
                e.x      = rc.x;
                e.y      = rc.y;
                e.width  = rc.width;
                e.height = rc.height;
                out.push_back(std::move(e));
            }
        });
    }
    return out;
}

wxMenuItem* find_menubar_item(wxMenuBar* bar, const std::string& path_or_label, std::optional<int> id, std::string& matched_path)
{
    if (bar == nullptr)
        return nullptr;
    const std::string target_low = lower_ascii_ui(path_or_label);
    for (std::size_t i = 0; i < bar->GetMenuCount(); ++i) {
        wxMenu*           menu      = bar->GetMenu(i);
        const std::string top_label = normalize_menu_label(bar->GetMenuLabelText(i));
        if (wxMenuItem* hit = search_menu_recursive(menu, top_label, target_low, id, matched_path))
            return hit;
    }
    return nullptr;
}

nlohmann::json inspect_ui_targets(wxWindow* root, const std::string& target, const std::string& query, bool include_hidden,
                                    std::size_t max_nodes)
{
    const std::string t_low = lower_ascii_ui(target.empty() ? std::string("wx") : target);
    const std::string q_low = lower_ascii_ui(query);
    if (t_low == "wx")
        return inspect_widget_tree(root, query, include_hidden, max_nodes);

    nlohmann::json nodes = nlohmann::json::array();
    const bool     all   = (t_low == "all");

    if (all) {
        nlohmann::json wx_nodes = inspect_widget_tree(root, query, include_hidden, max_nodes);
        for (auto& n : wx_nodes) {
            if (nodes.size() >= max_nodes)
                break;
            n["target"] = "wx";
            nodes.push_back(std::move(n));
        }
    }

    if ((all || t_low == "menu") && nodes.size() < max_nodes) {
        if (MainFrame* frame = wxGetApp().mainframe) {
            if (wxMenuBar* bar = frame->GetMenuBar()) {
                for (std::size_t i = 0; i < bar->GetMenuCount() && nodes.size() < max_nodes; ++i) {
                    collect_menu_items(bar->GetMenu(i), normalize_menu_label(bar->GetMenuLabelText(i)), q_low, max_nodes, nodes);
                }
            }
        }
    }

    if ((all || t_low == "toolbar") && nodes.size() < max_nodes) {
        if (root != nullptr) {
            walk_widgets(root, widget_class(root) + "[0]", include_hidden, [&](wxWindow* w, const std::string& loc, const std::string&) {
                if (nodes.size() >= max_nodes)
                    return;
                if (auto* tb = dynamic_cast<wxToolBar*>(w)) {
                    for (std::size_t i = 0; i < tb->GetToolsCount() && nodes.size() < max_nodes; ++i) {
                        if (const wxToolBarToolBase* tool = tb->GetToolByPos(static_cast<int>(i))) {
                            if (tool->IsSeparator())
                                continue;
                            const std::string lbl = into_u8(tool->GetLabel());
                            if (matches_query(q_low, {loc, lbl, into_u8(tool->GetShortHelp())})) {
                                nodes.push_back(nlohmann::json{
                                    {"target", "toolbar"},
                                    {"locator", loc + "/tool[" + std::to_string(i) + "]"},
                                    {"id", tool->GetId()},
                                    {"label", lbl},
                                    {"enabled", tb->GetToolEnabled(tool->GetId())},
                                });
                            }
                        }
                    }
                }
            });
        }
        if (Plater* plater = wxGetApp().plater()) {
            if (GLCanvas3D* canvas = plater->get_current_canvas3D()) {
                static const char* kCanvasToolbarItems[] = {"add",          "delete",         "delete_all",  "arrange",     "orient",
                                                            "cut",          "clone",          "split_object", "split_volume", "layersediting",
                                                            "add_plate",    "del_plate",      "fill_color"};
                for (const char* name : kCanvasToolbarItems) {
                    if (nodes.size() >= max_nodes)
                        break;
                    const int id = canvas->get_main_toolbar_item_id(name);
                    if (id >= 0 && matches_query(q_low, {name, std::to_string(id)})) {
                        nodes.push_back(nlohmann::json{
                            {"target", "toolbar"},
                            {"locator", std::string("canvas_toolbar:") + name},
                            {"name", name},
                            {"id", id},
                        });
                    }
                }
            }
        }
    }

    if ((all || t_low == "gizmo") && nodes.size() < max_nodes) {
        if (Plater* plater = wxGetApp().plater()) {
            if (GLCanvas3D* canvas = plater->get_current_canvas3D()) {
                const GLGizmosManager&      gm  = canvas->get_gizmos_manager();
                const GLGizmosManager::EType cur = gm.get_current_type();
                for (int t = 0; t < static_cast<int>(GLGizmosManager::Undefined) && nodes.size() < max_nodes; ++t) {
                    const auto        et   = static_cast<GLGizmosManager::EType>(t);
                    const std::string name = get_name_from_gizmo_etype(et);
                    if (name.empty())
                        continue;
                    if (matches_query(q_low, {name})) {
                        nodes.push_back(nlohmann::json{
                            {"target", "gizmo"},
                            {"locator", "gizmo:" + name},
                            {"name", name},
                            {"active", et == cur},
                        });
                    }
                }
            }
        }
    }

    if ((all || t_low == "object_list") && nodes.size() < max_nodes) {
        if (Plater* plater = wxGetApp().plater()) {
            const Model&     model = plater->model();
            const Selection& sel   = plater->get_selection();
            for (std::size_t i = 0; i < model.objects.size() && nodes.size() < max_nodes; ++i) {
                const ModelObject* obj = model.objects[i];
                if (obj == nullptr)
                    continue;
                if (matches_query(q_low, {obj->name, std::to_string(i)})) {
                    nodes.push_back(nlohmann::json{
                        {"target", "object_list"},
                        {"locator", "object[" + std::to_string(i) + "]"},
                        {"index", i},
                        {"name", obj->name},
                        {"volume_count", obj->volumes.size()},
                        {"selected", sel.get_content().count(static_cast<int>(i)) > 0},
                    });
                }
            }
        }
    }

    if ((all || t_low == "plate") && nodes.size() < max_nodes) {
        if (Plater* plater = wxGetApp().plater()) {
            PartPlateList& ppl = plater->get_partplate_list();
            for (int i = 0; i < ppl.get_plate_count() && nodes.size() < max_nodes; ++i) {
                if (PartPlate* p = ppl.get_plate(i)) {
                    if (matches_query(q_low, {p->get_plate_name(), std::to_string(i)})) {
                        nodes.push_back(nlohmann::json{
                            {"target", "plate"},
                            {"locator", "plate[" + std::to_string(i) + "]"},
                            {"index", i},
                            {"name", p->get_plate_name()},
                            {"current", i == ppl.get_curr_plate_index()},
                            {"object_count", p->get_objects_on_this_plate().size()},
                            {"sliced", p->is_slice_result_valid()},
                        });
                    }
                }
            }
        }
    }

    if ((all || t_low == "webview") && nodes.size() < max_nodes) {
        for (const WebViewEntry& wv : enumerate_webviews(root, include_hidden)) {
            if (nodes.size() >= max_nodes)
                break;
            if (matches_query(q_low, {wv.name, wv.title, wv.url, std::to_string(wv.index)})) {
                nodes.push_back(nlohmann::json{
                    {"target", "webview"},
                    {"locator", "webview[" + std::to_string(wv.index) + "]"},
                    {"index", wv.index},
                    {"id", wv.id},
                    {"name", wv.name},
                    {"title", wv.title},
                    {"url", wv.url},
                    {"shown", wv.shown},
                    {"rect", {{"x", wv.x}, {"y", wv.y}, {"width", wv.width}, {"height", wv.height}}},
                });
            }
        }
    }

    return nodes;
}

}}} // namespace Slic3r::GUI::Mcp
