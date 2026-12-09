#include "AgentActivityPanel.hpp"

#include "libslic3r_automation/ActivityLog.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <wx/button.h>
#include <wx/listctrl.h>
#include <wx/panel.h>
#include <wx/sizer.h>

#include <vector>

namespace Slic3r { namespace GUI {

AgentActivityPanel::AgentActivityPanel(wxWindow* parent, Automation::ActivityLog& log)
    : wxFrame(parent, wxID_ANY, _L("Agent Activity"), wxDefaultPosition, wxSize(760, 420),
              wxDEFAULT_FRAME_STYLE | wxFRAME_FLOAT_ON_PARENT)
    , m_log(log)
{
    auto* panel = new wxPanel(this);
    auto* root  = new wxBoxSizer(wxVERTICAL);

    m_list = new wxListCtrl(panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL | wxLC_HRULES);
    m_list->AppendColumn(_L("Time"), wxLIST_FORMAT_LEFT, 80);
    m_list->AppendColumn(_L("Source"), wxLIST_FORMAT_LEFT, 75);
    m_list->AppendColumn(_L("Client"), wxLIST_FORMAT_LEFT, 95);
    m_list->AppendColumn(_L("Tool"), wxLIST_FORMAT_LEFT, 150);
    m_list->AppendColumn(_L("Status"), wxLIST_FORMAT_LEFT, 75);
    m_list->AppendColumn(_L("ms"), wxLIST_FORMAT_RIGHT, 60);
    m_list->AppendColumn(_L("Summary"), wxLIST_FORMAT_LEFT, 220);

    auto* btn_bar   = new wxBoxSizer(wxHORIZONTAL);
    auto* clear_btn = new wxButton(panel, wxID_ANY, _L("Clear"));
    clear_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { m_log.clear(); });
    btn_bar->AddStretchSpacer(1);
    btn_bar->Add(clear_btn, 0, wxALL, 6);

    root->Add(m_list, 1, wxEXPAND | wxALL, 6);
    root->Add(btn_bar, 0, wxEXPAND);
    panel->SetSizer(root);

    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& e) {
        if (e.CanVeto()) {
            Hide();
            e.Veto();
            return;
        }
        e.Skip();
    });

    m_log.set_listener([this]() {
        CallAfter([this]() { refresh_entries(); });
    });

    refresh_entries();
}

AgentActivityPanel::~AgentActivityPanel()
{
    m_log.set_listener({});
}

void AgentActivityPanel::refresh_entries()
{
    if (m_list == nullptr)
        return;
    const std::vector<Automation::ActivityEntry> entries = m_log.entries();
    m_list->Freeze();
    m_list->DeleteAllItems();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e   = entries[i];
        const long  row = m_list->InsertItem(static_cast<long>(i), wxString::FromUTF8(e.timestamp));
        m_list->SetItem(row, 1, wxString::FromUTF8(e.source));
        m_list->SetItem(row, 2, wxString::FromUTF8(e.client));
        m_list->SetItem(row, 3, wxString::FromUTF8(e.tool));
        m_list->SetItem(row, 4, wxString::FromUTF8(e.status));
        m_list->SetItem(row, 5, wxString::Format("%lld", static_cast<long long>(e.duration_ms)));
        m_list->SetItem(row, 6, wxString::FromUTF8(e.summary));
    }
    if (!entries.empty())
        m_list->EnsureVisible(static_cast<long>(entries.size() - 1));
    m_list->Thaw();
}

}} // namespace Slic3r::GUI
