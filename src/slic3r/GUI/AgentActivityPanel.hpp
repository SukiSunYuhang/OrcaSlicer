#pragma once

#include <wx/frame.h>

class wxListCtrl;

namespace Slic3r {
namespace Automation {
class ActivityLog;
}

namespace GUI {

class AgentActivityPanel final : public wxFrame
{
public:
    AgentActivityPanel(wxWindow* parent, Automation::ActivityLog& log);
    ~AgentActivityPanel() override;

    void refresh_entries();

private:
    Automation::ActivityLog& m_log;
    wxListCtrl*              m_list = nullptr;
};

} // namespace GUI
} // namespace Slic3r
