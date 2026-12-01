#pragma once

#include <functional>
#include <optional>

class TabCtrl;
class wxDialog;
class wxPanel;
class wxWindow;

namespace Slic3r::GUI {

inline constexpr int MIX_HUB_WIDTH_DIP  = 1040;
inline constexpr int MIX_HUB_HEIGHT_DIP = 714;

enum class MixHubPage { Ratio, Cycle, Gradient, Decompose, Match, Cmyw, Cmyg };

constexpr bool is_batch_mix_page(MixHubPage page)
{ return page == MixHubPage::Decompose || page == MixHubPage::Cmyw || page == MixHubPage::Cmyg; }

struct MixHubTopTabs
{
    wxPanel* panel   = nullptr;
    TabCtrl* control = nullptr;

    void update(MixHubPage page, bool enabled = true);
};

MixHubTopTabs make_mix_hub_top_tabs(wxWindow* parent, bool full_spectrum_available, const std::function<void(MixHubPage)>& select);
wxPanel*      make_mix_hub_caption(wxDialog* dialog);
bool          confirm_add_second_mix_filament(wxWindow* parent);
std::optional<MixHubPage> choose_initial_mix_page(wxWindow* parent, bool full_spectrum_available);

} // namespace Slic3r::GUI
