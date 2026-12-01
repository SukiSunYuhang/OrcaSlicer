#include "MixedGradientStops.hpp"
#include "MixedFilamentDialog.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MFDTheme.hpp"
#include "MixedColorMatchHelpers.hpp"
#include "MixedGradientSelector.hpp"
#include "MixedColorMatchPanel.hpp"
#include "MixedFilamentBadge.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "PresetBundle.hpp"
#include "wxExtensions.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/RadioGroup.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/StaticBox.hpp"

#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/statline.h>
#include <wx/sizer.h>
#include <wx/bmpbuttn.h>
#include <wx/clrpicker.h>
#include <wx/colordlg.h>
#include <wx/wrapsizer.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>
#include <utility>
#include <set>
#include <sstream>

namespace Slic3r { namespace GUI {

static constexpr int SWATCH_SIZE  = 16;
static constexpr int PREVIEW_SIZE = 180;
static constexpr int PAGE_INSET = 32;
static constexpr int COLUMN_GAP = 24;
static constexpr int MODE_BUTTON_WIDTH = 112;
static constexpr int MODE_BUTTON_HEIGHT = 32;
static constexpr int ACTION_WIDTH = 142;
static constexpr int ACTION_HEIGHT = 40;
static constexpr int MIN_MATCH_PERCENT = 10;

static bool ratio_layer_preview = false;

static void clip_rounded_preview(wxDC& dc, wxWindow* panel)
{
    const wxSize size = panel->GetClientSize();
    dc.SetBackground(wxBrush(panel->GetParent()->GetBackgroundColour()));
    dc.Clear();
    if (size.x <= 0 || size.y <= 0)
        return;

    wxBitmap mask(size);
    wxMemoryDC mask_dc(mask);
    mask_dc.SetBackground(*wxWHITE_BRUSH);
    mask_dc.Clear();
    mask_dc.SetBrush(*wxBLACK_BRUSH);
    mask_dc.SetPen(*wxTRANSPARENT_PEN);
    mask_dc.DrawRoundedRectangle(wxRect(size), panel->FromDIP(8));
    mask_dc.SelectObject(wxNullBitmap);
    dc.SetDeviceClippingRegion(wxRegion(mask, *wxWHITE));
}

// ---------------------------------------------------------------------------
// Custom Figma-style range slider for match mode "Min mix ratio"
// ---------------------------------------------------------------------------
class MatchRangeSlider : public wxPanel
{
public:
    MatchRangeSlider(wxWindow* parent, int value, int minVal, int maxVal)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
        , m_value(value), m_min(minVal), m_max(maxVal)
    {
        SetInitialSize(wxSize(FromDIP(110), FromDIP(22)));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        Bind(wxEVT_PAINT, &MatchRangeSlider::on_paint, this);
        Bind(wxEVT_LEFT_DOWN, &MatchRangeSlider::on_left_down, this);
        Bind(wxEVT_LEFT_UP, &MatchRangeSlider::on_left_up, this);
        Bind(wxEVT_MOTION, &MatchRangeSlider::on_motion, this);
        Bind(wxEVT_MOUSE_CAPTURE_LOST, &MatchRangeSlider::on_capture_lost, this);
    }

    int value() const { return m_value; }
    void set_value(int v) { m_value = std::clamp(v, m_min, m_max); Refresh(); }

private:
    int m_value, m_min, m_max;
    bool m_dragging = false;

    int value_from_x(int x) const {
        int tw = std::max(4, GetClientSize().x - FromDIP(10));
        int tx = FromDIP(5);
        float frac = (float)(x - tx) / (float)tw;
        return m_min + (int)(frac * (m_max - m_min) + 0.5f);
    }

    void fire_event() {
        wxCommandEvent evt(wxEVT_SLIDER, GetId());
        evt.SetEventObject(this);
        ProcessWindowEvent(evt);
    }

    void on_paint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        wxSize sz = GetClientSize();
        // Erase entire background to prevent ghosting
        dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#FFFFFF"))));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(0, 0, sz.x, sz.y);

        int track_h = FromDIP(3);
        int track_y = (sz.y - track_h) / 2;
        int thumb_d = FromDIP(10);
        int track_x = FromDIP(5);
        int track_w = std::max(4, sz.x - thumb_d);

        dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#EBEBEB"))));
        dc.DrawRoundedRectangle(track_x, track_y, track_w, track_h, FromDIP(2));

        float frac = (float)(m_value - m_min) / (float)std::max(1, m_max - m_min);
        int active_w = std::max(0, (int)(track_w * frac));
        if (active_w > 0) {
            dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#009688"))));
            dc.DrawRoundedRectangle(track_x, track_y, active_w, track_h, FromDIP(2));
        }

        int thumb_x = track_x + active_w - thumb_d / 2;
        thumb_x = std::clamp(thumb_x, track_x - thumb_d/2, track_x + track_w - thumb_d/2);
        int thumb_y = (sz.y - thumb_d) / 2;
        dc.SetBrush(wxBrush(wxColour("#FFFFFF")));
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#009688")), FromDIP(1)));
        dc.DrawEllipse(thumb_x, thumb_y, thumb_d, thumb_d);
    }

    void on_left_down(wxMouseEvent& e) {
        m_dragging = true;
        if (!HasCapture()) CaptureMouse();
        int v = value_from_x(e.GetX());
        v = std::clamp(v, m_min, m_max);
        if (v != m_value) { m_value = v; Refresh(); fire_event(); }
    }

    void on_left_up(wxMouseEvent&) {
        if (m_dragging) { m_dragging = false; if (HasCapture()) ReleaseMouse(); }
    }

    void on_motion(wxMouseEvent& e) {
        if (!m_dragging) return;
        int v = value_from_x(e.GetX());
        v = std::clamp(v, m_min, m_max);
        if (v != m_value) { m_value = v; Refresh(); fire_event(); }
    }

    void on_capture_lost(wxMouseCaptureLostEvent&) { m_dragging = false; }
};

// ---------------------------------------------------------------------------
// Recommendation swatches, all drawn by one window
// ---------------------------------------------------------------------------
// The grid is rebuilt on every mode switch and offers a swatch for each pair and triple of
// filaments: hundreds with ten filaments, thousands at the physical limit. As one child
// window each they took about a millisecond apiece to create and nearly half that to
// destroy, which is what made switching modes lag. Here a swatch is a rectangle: laid out
// when the grid is filled, sampled and painted only when it scrolls into view.
class MixedSwatchGrid : public wxPanel
{
public:
    struct Swatch
    {
        MixedFilament         mf;              // display_color of a solid swatch, or the gradient recipe
        wxString              tooltip;
        int                   min_weight{100}; // smallest component share, for set_min_weight()
        std::function<void()> activate;        // run on click
    };
    struct Group
    {
        wxString            title;             // empty: no heading above the swatches
        std::vector<Swatch> swatches;
    };

    explicit MixedSwatchGrid(wxWindow* parent) : wxPanel(parent, wxID_ANY)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) { paint(); });
        Bind(wxEVT_MOTION, [this](wxMouseEvent& e) { hover(cell_at(e.GetPosition())); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) { hover(NONE); });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& e) {
            const size_t hit = cell_at(e.GetPosition());
            if (hit == NONE)
                return;
            // Copied first: the handler may refill the grid and with it this cell.
            const std::function<void()> activate = m_cells[hit].swatch.activate;
            if (activate)
                activate();
        });
    }

    // Replace the content. Every swatch is shown until set_min_weight() filters them.
    void set_groups(std::vector<Group> groups, const MixedFilamentDisplayContext& context, bool gradient_tiles)
    {
        m_context = context;
        m_gradient_tiles = gradient_tiles;
        m_cells.clear();
        m_titles.clear();
        m_min_weight = 0;
        hover(NONE);
        for (Group& group : groups) {
            for (Swatch& swatch : group.swatches)
                m_cells.push_back(Cell{std::move(swatch), m_titles.size()});
            m_titles.push_back(std::move(group.title));
        }
        layout();
    }

    // Hide the swatches whose smallest component share is below `min_weight` and close the gaps.
    void set_min_weight(int min_weight)
    {
        m_min_weight = min_weight;
        hover(NONE);
        layout();
    }

    void rescale() { layout(); }

private:
    static constexpr size_t NONE = size_t(-1);

    struct Cell
    {
        Swatch                swatch;
        size_t                group{0};
        wxRect                rect;           // empty while filtered out
        bool                  sampled{false}; // colors below are valid
        wxColour              solid;
        std::vector<wxColour> gradient;       // bottom to top; empty for a solid swatch
    };

    wxFont title_font() const { return m_gradient_tiles ? Label::Body_12.Bold() : Label::Body_12; }

    void layout()
    {
        const int size = FromDIP(m_gradient_tiles ? 22 : 32);
        const int gap = FromDIP(m_gradient_tiles ? 5 : 8);
        const int natural = FromDIP(274);
        const int columns = std::max(1, (natural + gap) / (size + gap));
        int       title_height = 0;
        {
            wxClientDC dc(this);
            dc.SetFont(title_font());
            // One pixel more than the text, the height a wxStaticText heading takes.
            title_height = dc.GetCharHeight() + 1;
        }
        m_title_y.assign(m_titles.size(), -1);
        int    y = 0, column = 0;
        size_t group = NONE;
        const auto close_group = [&]() {
            if (group == NONE)
                return;
            y += size;
            if (!m_titles[group].empty())
                y += FromDIP(12);
            column = 0;
        };
        for (Cell& cell : m_cells) {
            cell.rect = wxRect();
            if (cell.swatch.min_weight < m_min_weight)
                continue;
            if (cell.group != group) {
                close_group();
                group = cell.group;
                if (!m_titles[group].empty()) {
                    m_title_y[group] = y;
                    y += title_height + FromDIP(8);
                }
            }
            if (column == columns) {
                y += size + gap;
                column = 0;
            }
            cell.rect = wxRect(column * (size + gap), y, size, size);
            ++column;
        }
        close_group();
        // The height does not depend on the width, so a resize never changes the minimum size.
        SetMinSize(wxSize(natural, y));
        InvalidateBestSize();
        Refresh();
    }

    size_t cell_at(const wxPoint& point) const
    {
        for (size_t i = 0; i < m_cells.size(); ++i)
            if (m_cells[i].rect.Contains(point))
                return i;
        return NONE;
    }

    void hover(size_t cell)
    {
        if (cell == m_hovered)
            return;
        m_hovered = cell;
        if (cell == NONE)
            UnsetToolTip();
        else
            SetToolTip(m_cells[cell].swatch.tooltip);
    }

    void paint()
    {
        wxPaintDC    window_dc(this);
        const wxRect dirty = GetUpdateRegion().GetBox();
        if (dirty.IsEmpty())
            return;
        // Buffer only what is being repainted: the grid can be far taller than its viewport.
        wxBitmap   buffer(dirty.GetSize());
        wxMemoryDC dc(buffer);
        dc.SetDeviceOrigin(-dirty.x, -dirty.y);
        dc.SetBrush(wxBrush(GetBackgroundColour()));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(dirty);

        dc.SetFont(title_font());
        dc.SetTextForeground(MFDTheme::secondary_text());
        for (size_t group = 0; group < m_titles.size(); ++group)
            if (m_title_y[group] >= 0)
                dc.DrawText(m_titles[group], 0, m_title_y[group]);
        for (Cell& cell : m_cells)
            if (cell.rect.Intersects(dirty))
                draw(dc, cell);

        dc.SetDeviceOrigin(0, 0);
        window_dc.Blit(dirty.GetPosition(), dirty.GetSize(), &dc, wxPoint(0, 0));
    }

    // Drawn the way MixedFilamentBadge draws a swatch without a number.
    void draw(wxDC& dc, Cell& cell)
    {
        if (!cell.sampled) {
            cell.sampled = true;
            cell.solid   = parse_mixed_color(cell.swatch.mf.display_color);
            if (is_layer_gradient(cell.swatch.mf))
                for (int i = 0; i <= 64; ++i)
                    cell.gradient.emplace_back(mixed_gradient_display_color(cell.swatch.mf, m_context, double(i) / 64.0));
        }
        const wxRect& rect  = cell.rect;
        const auto    light = [](const wxColour& c) { return c.Red() > 224 && c.Green() > 224 && c.Blue() > 224; };
        bool          border;
        if (cell.gradient.size() >= 2) {
            for (int y = rect.GetBottom(); y >= rect.GetTop(); --y) {
                const double pos = double(rect.GetBottom() - y) / double(rect.GetHeight());
                dc.SetPen(wxPen(interpolate_color(cell.gradient, pos)));
                dc.DrawLine(rect.GetLeft(), y, rect.GetLeft() + rect.GetWidth(), y);
            }
            border = light(cell.gradient[0]) && light(cell.gradient[1]);
        } else {
            dc.SetBrush(wxBrush(cell.solid));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(rect);
            border = light(cell.solid);
        }
        // Very light swatches get an outline so they do not vanish into a light card.
        if (border) {
            dc.SetPen(*wxGREY_PEN);
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRectangle(rect);
        }
    }

    MixedFilamentDisplayContext m_context;
    std::vector<Cell>           m_cells;
    std::vector<wxString>       m_titles;  // one per group
    std::vector<int>            m_title_y; // -1 while the group has nothing to show
    int                         m_min_weight{0};
    bool                        m_gradient_tiles{false};
    size_t                      m_hovered{NONE};
};

// ---------------------------------------------------------------------------
// Constructors
// ---------------------------------------------------------------------------

MixedFilamentDialog::MixedFilamentDialog(wxWindow* parent,
                                     const std::vector<std::string>& filament_colours)
    : DPIDialog(parent, wxID_ANY, _L("Add Mixed Filament"),
                wxDefaultPosition, wxDefaultSize,
                wxRESIZE_BORDER | wxCLIP_CHILDREN)
    , m_filament_colours(filament_colours)
{
    m_result.component_a   = 1;
    m_result.component_b   = 2;
    m_result.mix_b_percent = 50;
    build_ui();
}

MixedFilamentDialog::MixedFilamentDialog(wxWindow* parent,
                                     const std::vector<std::string>& filament_colours,
                                     const Slic3r::MixedFilament& existing)
    : DPIDialog(parent, wxID_ANY, _L("Edit Mixed Filament"),
                wxDefaultPosition, wxDefaultSize,
                wxRESIZE_BORDER | wxCLIP_CHILDREN)
    , m_filament_colours(filament_colours)
    , m_result(existing)
{
    // Use saved UI mode when available (new format with cm token).
    // Fall back to heuristics for legacy rows without cm token.
    if (existing.ui_mode >= 0 && existing.ui_mode <= 3) {
        m_current_mode = existing.ui_mode;
    } else if (existing.gradient_enabled) {
        m_current_mode = MODE_GRADIENT;
    } else if (!MixedFilamentManager::normalize_manual_pattern(existing.manual_pattern).empty()) {
        m_current_mode = MODE_CYCLE;
    } else if (!existing.gradient_component_ids.empty() &&
             existing.distribution_mode == int(MixedFilament::Simple)) {
        m_current_mode = MODE_MATCH;
    } else if (!existing.gradient_component_ids.empty() &&
             existing.distribution_mode == int(MixedFilament::LayerCycle)) {
        // Legacy heuristic: distinguish match 3-color from ratio 3-color.
        // Fall back to MODE_MATCH when ratio_a/ratio_b are both ≤ 1.
        if (existing.ratio_a <= 1 && existing.ratio_b <= 1)
            m_current_mode = MODE_MATCH;
        else
            m_current_mode = MODE_RATIO;
    } else {
        m_current_mode = MODE_RATIO;
    }
    m_edit_seed        = existing;
    m_edit_source_mode = m_current_mode;

    // Determine gradient direction from existing configuration
    // Direction 0: A→B (component_a starts dominant, transitions to component_b)
    //              Implemented as: gradient_start > gradient_end (e.g., 0.8 → 0.2)
    // Direction 1: B→A (component_b starts dominant, transitions to component_a)
    //              Implemented as: gradient_start < gradient_end (e.g., 0.2 → 0.8)
    m_gradient_direction = (existing.gradient_start >= existing.gradient_end) ? 0 : 1;

    // Restore tri-picker weights from slash-separated weight string
    if (m_current_mode == MODE_RATIO && !existing.gradient_component_weights.empty()) {
        std::vector<int> vals;
        const char *p = existing.gradient_component_weights.c_str();
        while (*p) {
            char *end;
            int v = (int)std::strtol(p, &end, 10);
            if (end == p) break;
            vals.push_back(v);
            p = end;
            if (*p == '/') ++p;
        }
        if (vals.size() >= 3) {
            int total = 0;
            for (int v : vals) total += v;
            if (total > 0) {
                m_tri_wx = vals[0] / (double)total;
                m_tri_wy = vals[1] / (double)total;
                m_tri_wz = vals[2] / (double)total;
                // Clamp each weight to be at least 10% and at most 90%
                constexpr double MIN_WEIGHT = 0.10;
                constexpr double MAX_WEIGHT = 0.90;
                m_tri_wx = std::clamp(m_tri_wx, MIN_WEIGHT, MAX_WEIGHT);
                m_tri_wy = std::clamp(m_tri_wy, MIN_WEIGHT, MAX_WEIGHT);
                m_tri_wz = std::clamp(m_tri_wz, MIN_WEIGHT, MAX_WEIGHT);
                // Renormalize after clamping
                double sum = m_tri_wx + m_tri_wy + m_tri_wz;
                if (sum > 0) { m_tri_wx /= sum; m_tri_wy /= sum; m_tri_wz /= sum; }
            }
        }
    }

    build_ui();
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

wxBitmap MixedFilamentDialog::make_color_bitmap(const wxColour& c, int size)
{
    wxBitmap bmp(size, size);
    wxMemoryDC dc(bmp);
    dc.SetBackground(wxBrush(c));
    dc.Clear();
    return bmp;
}

int MixedFilamentDialog::max_filaments_for_mode(int mode) const
{
    if (mode == MODE_RATIO)    return 3;
    if (mode == MODE_GRADIENT)
        return std::min(4, int(m_filament_colours.size()));
    return 4;
}

void MixedFilamentDialog::EnableHubNavigation(std::function<void(MixHubPage)> navigate, bool full_spectrum_available)
{
    m_hub_top_tabs = make_mix_hub_top_tabs(this, full_spectrum_available, [this, navigate](MixHubPage page) {
        if (page == MixHubPage::Ratio) {
            if (GetHubPage() == MixHubPage::Match)
                SetHubPage(page);
        } else if (page != MixHubPage::Decompose || GetHubPage() != MixHubPage::Match) {
            navigate(page);
        }
    });
    GetSizer()->Insert(1, m_hub_top_tabs.panel, 0, wxEXPAND);

    m_decompose_button = new Button(m_mode_btn_container, _L("Decompose Mode"));
    m_decompose_button->SetMinSize(FromDIP(wxSize(MODE_BUTTON_WIDTH, MODE_BUTTON_HEIGHT)));
    m_decompose_button->SetCornerRadius(FromDIP(MODE_BUTTON_HEIGHT / 2));
    m_decompose_button->SetBorderWidth(0);
    m_decompose_button->SetFont(Label::Body_12);
    m_mode_btn_container->GetSizer()->Insert(0, m_decompose_button, 0, wxRIGHT, FromDIP(COLUMN_GAP));
    m_decompose_button->Bind(wxEVT_BUTTON, [navigate](wxCommandEvent&) { navigate(MixHubPage::Decompose); });
    update_mode_buttons();
    layout_content();
}

void MixedFilamentDialog::SetHubPage(MixHubPage page)
{
    switch (page) {
    case MixHubPage::Ratio:    select_mode(MODE_RATIO); break;
    case MixHubPage::Cycle:    select_mode(MODE_CYCLE); break;
    case MixHubPage::Gradient: select_mode(MODE_GRADIENT); break;
    case MixHubPage::Match:    select_mode(MODE_MATCH); break;
    default: break;
    }
}

MixHubPage MixedFilamentDialog::GetHubPage() const
{
    switch (m_current_mode) {
    case MODE_CYCLE:    return MixHubPage::Cycle;
    case MODE_GRADIENT: return MixHubPage::Gradient;
    case MODE_MATCH:    return MixHubPage::Match;
    default:            return MixHubPage::Ratio;
    }
}

void MixedFilamentDialog::select_mode(int mode_index)
{
    if (mode_index != m_current_mode)
        on_mode_changed(mode_index);
    update_mode_buttons();
    layout_content();
}

void MixedFilamentDialog::update_mode_buttons()
{
    const bool dark = MFDTheme::dialog_background() != *wxWHITE;
    const StateColor inactive_text(wxColour("#4A4A4A"));
    const StateColor inactive_background(wxColour("#F4F4F4"));
    const StateColor active_background(wxColour(dark ? "#BFE1DE" : "#DDF2F2"));
    const StateColor active_text(wxColour(dark ? "#242424" : "#007C70"));
    const bool specified = m_current_mode == MODE_MATCH;
    for (size_t i = 0; i < m_mode_buttons.size(); ++i) {
        Button* button = m_mode_buttons[i];
        const bool selected = int(i) == m_current_mode;
        button->SetBackgroundColor(selected ? active_background : inactive_background);
        button->SetTextColor(selected ? active_text : inactive_text);
        button->SetCanFocus(!selected);
        button->Show(!m_hub_top_tabs.panel || (specified ? i == MODE_MATCH : i != MODE_MATCH));
    }
    if (m_hub_top_tabs.panel) {
        m_hub_top_tabs.update(GetHubPage());
        m_decompose_button->SetBackgroundColor(inactive_background);
        m_decompose_button->SetTextColor(inactive_text);
        m_decompose_button->Show(specified);
    }
    m_mode_btn_container->Layout();
}

void MixedFilamentDialog::layout_content()
{
    if (!m_content_columns || !m_swatch_card)
        return;

    const bool wide = GetClientSize().x >= FromDIP(920);
    m_pane_columns->SetOrientation(wide ? wxHORIZONTAL : wxVERTICAL);
    auto* editor = m_pane_columns->GetItem(m_editor_pane);
    editor->SetProportion(wide ? 1 : 0);
    editor->SetFlag(wxEXPAND | (m_swatch_card->IsShown() ? (wide ? wxRIGHT : wxBOTTOM) : 0));

    m_content_columns->SetOrientation(wide ? wxHORIZONTAL : wxVERTICAL);
    m_content_columns->GetItem(m_preview_column)->SetFlag(wide ? wxRIGHT : wxBOTTOM);
    auto* form = m_content_columns->GetItem(m_form_column);
    form->SetProportion(wide ? 1 : 0);
    form->SetFlag(wxEXPAND);

    if (m_current_mode == MODE_MATCH) {
        const int target_height = m_match_target_preview->GetSizer()->CalcMin().y;
        const int input_height = m_match_input_card->GetSizer()->CalcMin().y;
        const int row_height = std::max(target_height, input_height);
        m_match_target_preview->SetMinSize(wxSize(-1, wide ? row_height : -1));
        m_match_input_card->SetMinSize(wxSize(-1, wide ? row_height : -1));
    }

    Layout();
    m_scrolled_content->Layout();
    m_scrolled_content->FitInside();

    // The input row and target preview share a divider in the wide Match layout.
    const bool show_divider = wide && m_current_mode == MODE_MATCH;
    if (m_match_divider && show_divider) {
        const int y = m_form_column->GetPosition().y + m_match_input_card->GetSize().y + FromDIP(8);
        m_match_divider->SetSize(0, y, m_editor_pane->GetClientSize().x, FromDIP(1));
        m_match_divider->Raise();
    }
    if (m_match_divider)
        m_match_divider->Show(show_divider);
}

void MixedFilamentDialog::fit_to_display(const wxSize& preferred)
{
    const int display = wxDisplay::GetFromWindow(GetParent() ? GetParent() : this);
    const auto space = wxDisplay(display == wxNOT_FOUND ? 0 : display).GetClientArea().GetSize();
    const int margin = FromDIP(24);
    const auto limit = wxSize(std::max(1, space.x - margin), std::max(1, space.y - margin));
    const auto desired = preferred.IsFullySpecified() ? preferred : FromDIP(wxSize(MIX_HUB_WIDTH_DIP, MIX_HUB_HEIGHT_DIP));
    const auto minimum = wxSize(std::min(limit.x, std::max(FromDIP(385), GetSizer()->CalcMin().x)),
                                std::min(limit.y, FromDIP(350)));
    SetMinSize(minimum);
    SetSize(wxSize(std::clamp(desired.x, minimum.x, limit.x), std::clamp(desired.y, minimum.y, limit.y)));
}

// ---------------------------------------------------------------------------
// UI construction
// ---------------------------------------------------------------------------

void MixedFilamentDialog::build_ui()
{
    build_mixed_filament_display_context(m_filament_colours);
    const auto content_background = MFDTheme::dialog_background();
    MFDTheme::apply_window(this, content_background);

    auto* top_sizer = new wxBoxSizer(wxVERTICAL);
    top_sizer->Add(make_mix_hub_caption(this), 0, wxEXPAND);
    m_scrolled_content = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                               wxHSCROLL | wxVSCROLL | wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE);
    m_scrolled_content->SetMinSize(wxSize(1, 1));
    MFDTheme::apply_window(m_scrolled_content, content_background);
    m_scrolled_content->SetScrollRate(FromDIP(8), FromDIP(8));
    auto* scroll_sizer = new wxBoxSizer(wxVERTICAL);
    m_pane_columns = new wxBoxSizer(wxHORIZONTAL);
    scroll_sizer->AddSpacer(FromDIP(20));
    scroll_sizer->Add(m_pane_columns, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(PAGE_INSET));
    scroll_sizer->AddSpacer(FromDIP(20));
    m_editor_pane = new wxPanel(m_scrolled_content);
    MFDTheme::apply_window(m_editor_pane, content_background);
    auto* editor_sizer = new wxBoxSizer(wxVERTICAL);
    m_editor_pane->SetSizer(editor_sizer);
    m_pane_columns->Add(m_editor_pane, 1, wxEXPAND | wxRIGHT, FromDIP(COLUMN_GAP));

    // ---- Mode tabs ----
    {
        m_mode_btn_container = new StaticBox(m_editor_pane, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        m_mode_btn_container->SetBorderWidth(0);
        m_mode_btn_container->SetBackgroundColor(
            StateColor(std::pair(wxColour("#FFFFFF"), (int)StateColor::Normal)));
        auto* mode_sizer = new wxWrapSizer(wxHORIZONTAL);
        const std::vector<wxString> mode_names = { _L("Ratio"), _L("Cycle"), _L("Match"), _L("Gradient") };

        m_mode_buttons.resize(mode_names.size());
        for (int i : {MODE_RATIO, MODE_GRADIENT, MODE_CYCLE, MODE_MATCH}) {
            auto* btn = new Button(m_mode_btn_container, mode_names[i]);
            btn->SetMinSize(FromDIP(wxSize(MODE_BUTTON_WIDTH, MODE_BUTTON_HEIGHT)));
            btn->SetPaddingSize(wxSize(FromDIP(6), FromDIP(2)));
            btn->SetCornerRadius(FromDIP(MODE_BUTTON_HEIGHT / 2));
            btn->SetBorderWidth(0);
            btn->SetFont(Label::Body_12);
            btn->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) { select_mode(i); });
            m_mode_buttons[i] = btn;
            mode_sizer->Add(btn, 0, wxRIGHT, FromDIP(COLUMN_GAP));
        }
        m_mode_btn_container->SetSizer(mode_sizer);
        update_mode_buttons();

        editor_sizer->Add(m_mode_btn_container, 0, wxEXPAND | wxBOTTOM, FromDIP(32));
    }

    m_content_columns = new wxBoxSizer(wxHORIZONTAL);
    editor_sizer->Add(m_content_columns, 1, wxEXPAND);

    m_preview_column = new wxPanel(m_editor_pane);
    MFDTheme::apply_window(m_preview_column, content_background);
    m_preview_column->SetMinSize(wxSize(FromDIP(PREVIEW_SIZE), -1));
    auto* previews = new wxBoxSizer(wxVERTICAL);
    m_preview_column->SetSizer(previews);
    m_content_columns->Add(m_preview_column, 0, wxRIGHT, FromDIP(COLUMN_GAP));
    m_form_column = new wxPanel(m_editor_pane);
    MFDTheme::apply_window(m_form_column, content_background);
    auto* forms = new wxBoxSizer(wxVERTICAL);
    m_form_column->SetSizer(forms);
    m_content_columns->Add(m_form_column, 1, wxEXPAND);

    m_match_divider = new wxPanel(m_editor_pane);
    MFDTheme::apply_window(m_match_divider, MFDTheme::divider());
    m_match_divider->Hide();

    auto preview_group = [this, previews, content_background]() {
        auto* panel = new wxPanel(m_preview_column);
        MFDTheme::apply_window(panel, content_background);
        panel->SetSizer(new wxBoxSizer(wxVERTICAL));
        previews->Add(panel, 0, wxEXPAND | wxBOTTOM, FromDIP(16));
        return panel;
    };
    auto preview_caption = [this](wxPanel* panel, const wxString& caption) {
        auto* label = new wxStaticText(panel, wxID_ANY, caption);
        label->SetFont(Label::Body_12);
        MFDTheme::apply_text(label, MFDTheme::secondary_text(), m_scrolled_content->GetBackgroundColour());
        panel->GetSizer()->Add(label, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(8));
    };
    auto description = [this](wxWindow* parent, const wxString& text, const wxColour& background) {
        auto* label = new Label(parent, Label::Body_12, text, wxST_NO_AUTORESIZE);
        label->SetMinSize(wxSize(1, label->GetCharHeight()));
        MFDTheme::apply_text(label, MFDTheme::secondary_text(), background);
        label->Bind(wxEVT_SIZE, [this, label, text](wxSizeEvent& event) {
            event.Skip();
            const int width = event.GetSize().x;
            if (width <= 1)
                return;

            wxClientDC dc(label);
            dc.SetFont(label->GetFont());
            wxString wrapped;
            const int height = Label::split_lines(dc, width, text, wrapped).y;
            label->SetLabel(wrapped);
            if (label->GetMinHeight() != height) {
                label->SetMinSize(wxSize(1, height));
                // A scrollbar can change the available width during layout.
                CallAfter([this] { layout_content(); });
            }
        });
        return label;
    };
    auto preview_surface = [this](wxPanel* panel) {
        auto* surface = new wxPanel(panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
        MFDTheme::apply_window(surface, panel->GetBackgroundColour());
        surface->SetMinSize(FromDIP(wxSize(PREVIEW_SIZE, PREVIEW_SIZE)));
        surface->SetBackgroundStyle(wxBG_STYLE_PAINT);
        panel->GetSizer()->Add(surface, 0, wxEXPAND);
        return surface;
    };
    auto preview_switch = [](wxPanel* surface, bool& layer) {
        // A child of the painted surface remains visible during buffered repaints.
        auto* button = new Button(surface, wxEmptyString, "icon_swap_groups", wxBORDER_NONE, 15);
        const bool dark = wxGetApp().dark_mode();
        const wxColour background(dark ? "#FEFEFE" : "#F4F4F4");
        button->SetBorderWidth(surface->FromDIP(1));
        button->SetCornerRadius(surface->FromDIP(4));
        button->SetPaddingSize(wxSize(0, 0));
        button->SetBorderColor(StateColor(
            std::pair(wxColour("#009688"), int(StateColor::Focused)),
            std::pair(background, int(StateColor::Normal))));
        button->SetBackgroundColor(StateColor(
            std::pair(dark ? background : wxColour("#BFE1DE"), int(StateColor::Hovered)),
            std::pair(background, int(StateColor::Normal))));
        const auto update_name = [button, selected = &layer] {
            const auto label = *selected ? _L("Color Preview") : _L("Layer Preview");
            button->SetName(label);
            button->SetToolTip(label);
        };
        const auto position = [surface, button] {
            const int edge = surface->FromDIP(8);
            const int size = surface->FromDIP(24);
            button->SetSize(std::max(0, surface->GetClientSize().x - size - edge), edge, size, size);
        };
        button->Bind(wxEVT_BUTTON, [surface, selected = &layer, update_name](wxCommandEvent&) {
            *selected = !*selected;
            update_name();
            surface->Refresh(false);
        });
        surface->Bind(wxEVT_SIZE, [position](wxSizeEvent& event) {
            position();
            event.Skip();
        });
        update_name();
        position();
    };
    auto draw_color_preview = [this](wxDC& dc) {
        dc.SetBackground(wxBrush(parse_mixed_color(compute_preview_color())));
        dc.Clear();
    };
    auto effect_preview = [this, &preview_switch, &preview_surface, &preview_caption, draw_color_preview](
        wxPanel* group, bool& layer_preview) {
        auto* surface = preview_surface(group);
        surface->Bind(wxEVT_PAINT, [this, surface, selected = &layer_preview, draw_color_preview](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(surface);
            clip_rounded_preview(dc, surface);
            if (*selected)
                draw_strip(dc, surface);
            else
                draw_color_preview(dc);
        });
        preview_switch(surface, layer_preview);
        preview_caption(group, _L("Effect Preview"));
        return surface;
    };

    // Error banner (red, blocks confirm)
    {
        m_error_panel = new wxPanel(m_form_column, wxID_ANY, wxDefaultPosition,
                                     wxDefaultSize, wxBORDER_NONE | wxTAB_TRAVERSAL);
        m_error_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FDE8E8")));
        m_error_panel->Hide();
        auto* err_sizer = new wxBoxSizer(wxHORIZONTAL);
        ScalableBitmap error_bmp(m_error_panel, "error_icon_red_exclamation", 14);
        auto* error_icon = new wxStaticBitmap(m_error_panel, wxID_ANY, error_bmp.bmp());
        err_sizer->Add(error_icon, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(12));
        err_sizer->AddSpacer(FromDIP(4));
        m_error_text = new Label(m_error_panel, Label::Body_12, wxEmptyString, LB_AUTO_WRAP);
        m_error_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#D32F2F")));
        err_sizer->Add(m_error_text, 1, wxALL, FromDIP(8));
        m_error_panel->SetSizer(err_sizer);
    }

    // Warning banner (orange, advisory, confirm stays enabled)
    {
        m_warning_panel = new wxPanel(m_form_column, wxID_ANY, wxDefaultPosition,
                                       wxDefaultSize, wxBORDER_NONE | wxTAB_TRAVERSAL);
        m_warning_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFF3EB")));
        m_warning_panel->Hide();
        auto* warn_sizer = new wxBoxSizer(wxHORIZONTAL);
        ScalableBitmap warn_bmp(m_warning_panel, "icon_warning_triangle", 14);
        auto* warn_icon = new wxStaticBitmap(m_warning_panel, wxID_ANY, warn_bmp.bmp());
        warn_sizer->Add(warn_icon, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(12));
        warn_sizer->AddSpacer(FromDIP(4));
        m_warning_text = new Label(m_warning_panel, Label::Body_12, wxEmptyString, LB_AUTO_WRAP);
        m_warning_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#FF842D")));
        warn_sizer->Add(m_warning_text, 1, wxALL, FromDIP(8));
        m_warning_panel->SetSizer(warn_sizer);
    }

    // ======== Card 1: Match Input (match mode: filament badges + target color) ========
    {
        m_match_input_card = new StaticBox(m_form_column, wxID_ANY, wxDefaultPosition,
                                           wxDefaultSize, wxBORDER_NONE);
        m_match_input_card->SetBorderWidth(0);
        auto* card1_sizer = new wxBoxSizer(wxVERTICAL);

        auto* filament_label = new wxStaticText(m_match_input_card, wxID_ANY, _L("Filaments"));
        filament_label->SetFont(Label::Body_14);
        filament_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        filament_label->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        card1_sizer->Add(filament_label, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
        card1_sizer->AddSpacer(FromDIP(12));

        m_match_badges_panel = new wxPanel(m_match_input_card, wxID_ANY, wxDefaultPosition,
                                           wxDefaultSize, wxBORDER_NONE);
        m_match_badges_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_match_badges_sizer = new wxWrapSizer(wxHORIZONTAL);
        MixedFilamentDisplayContext ctx;
        ctx.num_physical = m_filament_colours.size();
        ctx.physical_colors = m_filament_colours;
        for (int fid = 0; fid < (int)m_filament_colours.size(); ++fid) {
            MixedFilament mf;
            mf.display_color = m_filament_colours[fid];
            mf.custom = true;
            auto* badge = new MixedFilamentBadge(m_match_badges_panel, wxID_ANY, fid + 1,
                                                  mf, ctx, true, 20);
            const wxString label = wxString::Format(_L("Use filament %d as the target color"), fid + 1);
            badge->SetName(label);
            badge->SetToolTip(label);
            auto select_color = [this, fid] {
                set_match_target(parse_mixed_color(m_filament_colours[fid]));
            };
            badge->Bind(wxEVT_BUTTON, [select_color](wxCommandEvent&) { select_color(); });
            badge->Bind(wxEVT_KEY_DOWN, [select_color](wxKeyEvent& evt) {
                if (evt.GetKeyCode() == WXK_SPACE || evt.GetKeyCode() == WXK_RETURN)
                    select_color();
                else
                    evt.Skip();
            });
            m_match_badges_sizer->Add(badge, 0, wxRIGHT | wxBOTTOM, FromDIP(12));
        }
        m_match_badges_panel->SetSizer(m_match_badges_sizer);
        card1_sizer->Add(m_match_badges_panel, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));

        // Target Color label
        auto* target_label = new wxStaticText(m_match_input_card, wxID_ANY, _L("Target Color"));
        target_label->SetFont(Label::Body_14);
        target_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        target_label->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        card1_sizer->Add(target_label, 0, wxLEFT | wxRIGHT, FromDIP(16));
        card1_sizer->AddSpacer(FromDIP(6));
        auto* target_help = description(m_match_input_card,
            _L("Choose a filament above or enter a Hex color. The slicer mixes two or three filaments to match it."),
            MFDTheme::card_background());
        card1_sizer->Add(target_help, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
        card1_sizer->AddSpacer(FromDIP(8));

        wxColour default_target("#26A69A");

        m_match_target_preview = preview_group();
        m_match_target_picker = preview_surface(m_match_target_preview);
        m_match_target_picker->SetName(_L("Target Color"));
        m_match_target_picker->SetToolTip(_L("Target Color"));
        m_match_target_picker->SetCursor(wxCursor(wxCURSOR_HAND));
        m_match_target_picker->SetBackgroundColour(default_target);
        m_match_target_picker->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(m_match_target_picker);
            clip_rounded_preview(dc, m_match_target_picker);
            dc.SetBackground(wxBrush(m_match_target_picker->GetBackgroundColour()));
            dc.Clear();
            if (m_match_target_picker->HasFocus()) {
                wxRect bounds(m_match_target_picker->GetClientSize());
                bounds.Deflate(FromDIP(3));
                dc.SetBrush(*wxTRANSPARENT_BRUSH);
                dc.SetPen(wxPen(MFDTheme::primary_text(), FromDIP(2)));
                dc.DrawRoundedRectangle(bounds, FromDIP(6));
            }
        });
        const auto pick_target_color = [this] {
            wxColourData data;
            data.SetColour(m_match_target_picker->GetBackgroundColour());
            wxColourDialog dlg(this, &data);
            if (dlg.ShowModal() == wxID_OK)
                set_match_target(dlg.GetColourData().GetColour());
        };
        m_match_target_picker->Bind(wxEVT_LEFT_DOWN, [pick_target_color](wxMouseEvent&) {
            pick_target_color();
        });
        m_match_target_picker->Bind(wxEVT_KEY_DOWN, [pick_target_color](wxKeyEvent& event) {
            const int key = event.GetKeyCode();
            if (key == WXK_SPACE || key == WXK_RETURN || key == WXK_NUMPAD_ENTER)
                pick_target_color();
            else
                event.Skip();
        });
        const auto refresh_focus = [this](wxFocusEvent& event) {
            m_match_target_picker->Refresh(false);
            event.Skip();
        };
        m_match_target_picker->Bind(wxEVT_SET_FOCUS, refresh_focus);
        m_match_target_picker->Bind(wxEVT_KILL_FOCUS, refresh_focus);
        preview_caption(m_match_target_preview, _L("Target Color"));

        auto* hex_wrapper = new wxPanel(m_match_input_card, wxID_ANY, wxDefaultPosition,
                                         FromDIP(wxSize(109, 34)));
        m_match_hex_wrapper = hex_wrapper;
        hex_wrapper->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        hex_wrapper->SetMinSize(FromDIP(wxSize(109, 34)));
        hex_wrapper->SetBackgroundStyle(wxBG_STYLE_PAINT);
        hex_wrapper->Bind(wxEVT_PAINT, [this](wxPaintEvent& evt) {
            wxWindow* w = dynamic_cast<wxWindow*>(evt.GetEventObject());
            if (!w) return;
            wxPaintDC dc(w);
            wxSize sz = w->GetClientSize();
            dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#FFFFFF"))));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(0, 0, sz.x, sz.y);
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.SetPen(wxPen(m_match_hex_error ? StateColor::darkModeColorFor(wxColour("#FF0000")) : StateColor::darkModeColorFor(wxColour("#009688")), 1));
            dc.DrawRectangle(0, 0, sz.x, sz.y);
        });
        auto* hex_sizer = new wxBoxSizer(wxHORIZONTAL);

        auto* hex_label = new wxStaticText(hex_wrapper, wxID_ANY, "Hex:");
        hex_label->SetFont(Label::Body_12);
        hex_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#8F8F8F")));
        hex_label->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        hex_sizer->Add(hex_label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(9));
        hex_sizer->AddSpacer(FromDIP(4));

        auto* hash_label = new wxStaticText(hex_wrapper, wxID_ANY, "#");
        hash_label->SetFont(Label::Body_12);
        hash_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#8F8F8F")));
        hash_label->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        hex_sizer->Add(hash_label, 0, wxALIGN_CENTER_VERTICAL);
        hex_sizer->AddSpacer(FromDIP(2));

        m_match_hex_input = new wxTextCtrl(hex_wrapper, wxID_ANY,
                                           default_target.GetAsString(wxC2S_HTML_SYNTAX).Mid(1),
                                           wxDefaultPosition, wxSize(FromDIP(52), -1),
                                           wxTE_PROCESS_ENTER | wxBORDER_NONE);
        m_match_hex_input->SetFont(Label::Body_12);
        m_match_hex_input->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        m_match_hex_input->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_match_hex_input->SetMaxLength(6);
        // Prevent wxEVT_TEXT_ENTER from propagating to dialog default button
        auto apply_hex = [this](wxCommandEvent&) {
            wxString val = m_match_hex_input->GetValue();
            val.Trim(true).Trim(false);
            wxColour parsed;
            if (val.length() == 6 && try_parse_color_match_hex(val, parsed)) {
                if (m_match_hex_error || parsed != m_match_target_picker->GetBackgroundColour() || !m_match_target_changed)
                    set_match_target(parsed);
            } else {
                m_match_hex_error = true;
                if (m_match_hex_wrapper) m_match_hex_wrapper->Refresh();
                refresh_match_reset();
                update_compatibility_warning();
            }
        };
        m_match_hex_input->Bind(wxEVT_TEXT_ENTER, apply_hex);
        m_match_hex_input->Bind(wxEVT_TEXT, apply_hex);
        hex_sizer->Add(m_match_hex_input, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(9));
        hex_wrapper->SetSizer(hex_sizer);
        card1_sizer->Add(hex_wrapper, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
        m_match_hex_error_text = description(m_match_input_card, _L("Please enter a valid 6-digit Hex value."),
                                             MFDTheme::card_background());
        m_match_hex_error_text->SetForegroundColour(MFDTheme::error_text());
        m_match_hex_error_text->Hide();
        card1_sizer->Add(m_match_hex_error_text, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
        card1_sizer->AddSpacer(FromDIP(16));

        m_match_input_card->SetSizer(card1_sizer);
        forms->Add(m_match_input_card, 0, wxEXPAND | wxBOTTOM, FromDIP(16));
    }
    // ======== Card A: Filament Selection ========
    {
        m_filament_card = new StaticBox(m_form_column, wxID_ANY, wxDefaultPosition,
                                         wxDefaultSize, wxBORDER_NONE);
        m_filament_card->SetBorderWidth(0);
        m_filament_card_sizer = new wxBoxSizer(wxVERTICAL);

        // Title row with add/remove/swap buttons
        auto* card_title_row = new wxBoxSizer(wxHORIZONTAL);
        m_filament_card_title = new wxStaticText(m_filament_card, wxID_ANY, _L("Select filaments to mix"));
        m_filament_card_title->SetFont(Label::Body_14);
        m_filament_card_title->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        m_filament_card_title->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        card_title_row->Add(m_filament_card_title, 1, wxALIGN_CENTER_VERTICAL);

        m_btn_swap_gradient_dir = new ScalableButton(m_filament_card, wxID_ANY, "reverse_arrow");
        m_btn_swap_gradient_dir->SetToolTip(_L("Swap filaments"));
        m_btn_swap_gradient_dir->SetMinSize(wxSize(FromDIP(24), FromDIP(24)));
        m_btn_swap_gradient_dir->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (m_filament_rows.size() < 2) return;
            std::vector<int> selections;
            for (int i = 0; i < m_filament_rows.size(); ++i)
                selections.push_back(get_filament_index((int)i));
            std::swap(selections[0], selections[1]);
            m_gradient_direction = 0;
            rebuild_all_combos_with_selections(selections);
            sync_rows_to_result();
            update_preview();
            update_compatibility_warning();
        });
        card_title_row->Add(m_btn_swap_gradient_dir, 0, wxALIGN_CENTER_VERTICAL);

        // Remove filament button
        m_btn_remove_filament = new ScalableButton(m_filament_card, wxID_ANY, "icon_minus");
        m_btn_remove_filament->SetToolTip(_L("Remove last filament"));
        m_btn_remove_filament->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            sync_rows_to_result();
            int new_count = std::max(2, (int)m_filament_rows.size() - 1);
            if (m_current_mode == MODE_RATIO && new_count == 2) {
                m_tri_wx = 0.33; m_tri_wy = 0.33; m_tri_wz = 0.34;
            }
            resize_gradient_ids(new_count);
            wxWeakRef<wxWindow> weak_self(this);
            CallAfter([weak_self]() {
                if (!weak_self) return;
                auto* self = static_cast<MixedFilamentDialog*>(weak_self.get());
                self->rebuild_filament_rows();
                self->update_compatibility_warning();
                self->layout_content();
            });
        });
        card_title_row->Add(m_btn_remove_filament, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));

        // Add filament button
        m_btn_add_filament = new ScalableButton(m_filament_card, wxID_ANY, "icon_plus");
        m_btn_add_filament->SetToolTip(_L("Add one filament"));
        m_btn_add_filament->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (m_filament_rows.size() >= m_filament_colours.size())
                return;
            sync_rows_to_result();
            resize_gradient_ids((int)m_filament_rows.size() + 1);
            wxWeakRef<wxWindow> weak_self(this);
            CallAfter([weak_self]() {
                if (!weak_self) return;
                auto* self = static_cast<MixedFilamentDialog*>(weak_self.get());
                self->rebuild_filament_rows();
                self->update_compatibility_warning();
                self->layout_content();
            });
        });
        card_title_row->Add(m_btn_add_filament, 0, wxALIGN_CENTER_VERTICAL);
        m_filament_card_sizer->Add(card_title_row, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, FromDIP(16));

        m_filament_card_sizer->AddSpacer(FromDIP(12));

        // Filament rows panel
        m_filament_rows_panel = new wxPanel(m_filament_card);
        m_filament_rows_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_filament_rows_sizer = new wxBoxSizer(wxVERTICAL);
        m_filament_rows_panel->SetSizer(m_filament_rows_sizer);
        m_filament_card_sizer->Add(m_filament_rows_panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));

        m_filament_card->SetSizer(m_filament_card_sizer);
        m_filament_card->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& evt) { this->SetFocus(); evt.Skip(); });
        forms->Add(m_filament_card, 0, wxEXPAND | wxBOTTOM, FromDIP(6));
    }

    // ======== Card B: Mix Ratio (Ratio mode) ========
    {
        m_ratio_card = new StaticBox(m_form_column, wxID_ANY, wxDefaultPosition,
                                      wxDefaultSize, wxBORDER_NONE);
        m_ratio_card->SetBorderWidth(0);
        m_ratio_card_sizer = new wxBoxSizer(wxVERTICAL);

        // Title
        auto* ratio_title = new wxStaticText(m_ratio_card, wxID_ANY, _L("Mixing Ratio"));
        ratio_title->SetFont(Label::Body_14);
        ratio_title->SetToolTip(_L("Proportion of each filament in the mix. Drag the slider to change the ratio."));
        ratio_title->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        ratio_title->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_ratio_card_sizer->Add(ratio_title, 0, wxTOP | wxLEFT | wxRIGHT, FromDIP(16));

        // Compute initial values
        int initial_val = m_result.mix_b_percent;
        wxColour col_a = (!m_filament_colours.empty())
            ? parse_mixed_color(m_filament_colours[std::clamp((int)m_result.component_a - 1, 0, (int)m_filament_colours.size() - 1)])
            : wxColour(128, 128, 128);
        wxColour col_b = (m_filament_colours.size() > 1)
            ? parse_mixed_color(m_filament_colours[std::clamp((int)m_result.component_b - 1, 0, (int)m_filament_colours.size() - 1)])
            : col_a;

        // ---- Gradient bar (2-color) ----
        m_ratio_gradient_spacer = m_ratio_card_sizer->AddSpacer(FromDIP(10));
        m_gradient_selector = new MixedGradientSelector(m_ratio_card, col_a, col_b, initial_val);
        m_gradient_selector->SetMinSize(FromDIP(wxSize(200, 30)));
        m_ratio_card_sizer->Add(m_gradient_selector, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));

        // ---- Tri picker (3-color) ----
        m_ratio_tri_spacer = m_ratio_card_sizer->AddSpacer(FromDIP(12));
        build_tri_picker(m_ratio_card);
        m_ratio_card_sizer->Add(m_tri_picker, 0, wxALIGN_LEFT | wxLEFT | wxRIGHT, FromDIP(16));

        // ---- Legend panel (dynamic swatches + percentage labels) ----
        m_ratio_card_sizer->AddSpacer(FromDIP(12));
        m_legend_panel = new wxPanel(m_ratio_card, wxID_ANY, wxDefaultPosition, wxDefaultSize);
        m_legend_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_legend_sizer = new wxBoxSizer(wxHORIZONTAL);
        m_legend_panel->SetSizer(m_legend_sizer);
        m_ratio_card_sizer->Add(m_legend_panel, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));

        m_ratio_card_sizer->AddSpacer(FromDIP(16));
        m_ratio_preview = preview_group();
        m_ratio_preview_surface = effect_preview(m_ratio_preview, ratio_layer_preview);

        m_ratio_card->SetSizer(m_ratio_card_sizer);
        m_ratio_card->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& evt) { this->SetFocus(); evt.Skip(); });
        forms->Add(m_ratio_card, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
    }

    // ======== Match Mix Ratio Card (match mode's own card) ========
    {
        m_match_ratio_card = new StaticBox(m_form_column, wxID_ANY, wxDefaultPosition,
                                           wxDefaultSize, wxBORDER_NONE);
        m_match_ratio_card->SetBorderWidth(0);
        m_match_ratio_card_sizer = new wxBoxSizer(wxVERTICAL);

        // Title: 混合比例 (Figma: 14px Medium)
        auto* match_title = new wxStaticText(m_match_ratio_card, wxID_ANY, _L("Mixing Result"));
        match_title->SetFont(Label::Body_14);
        match_title->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        match_title->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        auto* match_title_row = new wxBoxSizer(wxHORIZONTAL);
        match_title_row->Add(match_title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));
        m_match_reset = new Button(m_match_ratio_card, wxEmptyString, "revert_btn", wxBORDER_NONE, 14);
        m_match_reset->SetPaddingSize(FromDIP(wxSize(4, 4)));
        m_match_reset->SetBorderWidth(0);
        m_match_reset->SetBackgroundColor(StateColor());
        m_match_reset->SetName(_L("Reset"));
        m_match_reset->SetToolTip(_L("Recalculate the recipe for the target color."));
        m_match_reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            set_match_target(m_match_target_picker->GetBackgroundColour());
        });
        m_match_reset->Hide();
        match_title_row->Add(m_match_reset, 0, wxALIGN_CENTER_VERTICAL);
        m_match_ratio_card_sizer->Add(match_title_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));

        wxColour def_ca = (!m_filament_colours.empty())
            ? parse_mixed_color(m_filament_colours[0]) : wxColour(128,128,128);
        wxColour def_cb = (m_filament_colours.size() > 1)
            ? parse_mixed_color(m_filament_colours[1]) : def_ca;
        m_match_gradient_selector = new MixedGradientSelector(m_match_ratio_card, def_ca, def_cb, 50);
        m_match_gradient_selector->SetMinSize(FromDIP(wxSize(200, 30)));
        m_match_gradient_selector->set_min_max(m_match_min_pct, 100 - m_match_min_pct);
        m_match_gradient_spacer = m_match_ratio_card_sizer->AddSpacer(FromDIP(10));
        m_match_ratio_card_sizer->Add(m_match_gradient_selector, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));

        m_match_tri_spacer = m_match_ratio_card_sizer->AddSpacer(FromDIP(12));
        build_match_tri_picker(m_match_ratio_card);
        m_match_ratio_card_sizer->Add(m_match_tri_picker, 0, wxALIGN_LEFT | wxLEFT | wxRIGHT, FromDIP(16));

        // Legend panel (gap-[6px] below tri-picker per Figma)
        m_match_ratio_card_sizer->AddSpacer(FromDIP(12));
        m_match_legend_panel = new wxPanel(m_match_ratio_card, wxID_ANY, wxDefaultPosition, wxDefaultSize);
        m_match_legend_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_match_legend_sizer = new wxBoxSizer(wxHORIZONTAL);
        m_match_legend_panel->SetSizer(m_match_legend_sizer);
        m_match_ratio_card_sizer->Add(m_match_legend_panel, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));

        // Range slider row: 最低混色比例
        {
            m_match_range_row = new wxPanel(m_match_ratio_card, wxID_ANY, wxDefaultPosition, wxDefaultSize);
            m_match_range_row->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
            auto* range_sizer = new wxBoxSizer(wxVERTICAL);
            auto* range_label = new wxStaticText(m_match_range_row, wxID_ANY, _L("Min Mix Ratio"));
            range_label->SetFont(Label::Body_14);
            range_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
            range_label->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
            range_sizer->Add(range_label, 0, wxBOTTOM, FromDIP(6));
            auto* range_controls = new wxBoxSizer(wxHORIZONTAL);
            m_match_range_slider = new MatchRangeSlider(m_match_range_row, m_match_min_pct, MIN_MATCH_PERCENT, 50);
            const wxString min_help = _L("The smallest share any filament can have. Raise it to avoid colors too subtle to print reliably.");
            range_label->SetToolTip(min_help);
            m_match_range_slider->SetToolTip(min_help);
            range_controls->Add(m_match_range_slider, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
            m_match_range_value = new wxStaticText(m_match_range_row, wxID_ANY,
                                                    wxString::Format("%d%%", m_match_min_pct));
            m_match_range_value->SetFont(Label::Body_12);
            m_match_range_value->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
            m_match_range_value->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
            range_controls->Add(m_match_range_value, 0, wxALIGN_CENTER_VERTICAL);
            range_sizer->Add(range_controls, 0, wxEXPAND);
            m_match_range_slider->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) {
                const int new_min = std::clamp(m_match_range_slider->value(), MIN_MATCH_PERCENT, 50);
                m_match_range_value->SetLabel(wxString::Format("%d%%", new_min));
                if (m_match_gradient_selector)
                    m_match_gradient_selector->set_min_max(new_min, 100 - new_min);
                bool visibility_changed = false;
                for (int w : m_swatch_min_weights) {
                    if ((w >= m_match_min_pct) != (w >= new_min)) {
                        visibility_changed = true;
                        break;
                    }
                }
                m_match_min_pct = new_min;
                if (visibility_changed)
                    rebuild_swatch_sizer();
                clamp_match_ratio_to_minimum();
                if (m_match_panel) {
                    m_match_panel->set_min_component_percent(new_min, m_match_target_changed);
                    m_match_result_adjusted = false;
                    refresh_match_reset();
                    update_ratio_or_tri_visibility();
                    update_compatibility_warning();
                }
            });
            m_match_range_row->SetSizer(range_sizer);
            m_match_ratio_card_sizer->Add(m_match_range_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
        }

        m_match_ratio_card_sizer->AddSpacer(FromDIP(16));
        m_match_result_preview = preview_group();
        m_match_blend_panel = preview_surface(m_match_result_preview);
        m_match_blend_panel->Bind(wxEVT_PAINT, [this, draw_color_preview](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(m_match_blend_panel);
            clip_rounded_preview(dc, m_match_blend_panel);
            draw_color_preview(dc);
        });
        preview_caption(m_match_result_preview, _L("Effect Preview"));

        m_match_gradient_selector->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) {
            // Sync tri weights to slider for strip preview + legend
            int val = std::clamp(m_match_gradient_selector->value(), m_match_min_pct, 100 - m_match_min_pct);
            m_match_tri_wx = (100 - val) / 100.0;
            m_match_tri_wy = val / 100.0;
            m_match_tri_weights = {m_match_tri_wx, m_match_tri_wy};
            update_match_legend_labels();
            if (m_match_blend_panel)   m_match_blend_panel->Refresh();
            mark_match_adjusted();
            update_compatibility_warning();
        });

        m_match_ratio_card->SetSizer(m_match_ratio_card_sizer);
        forms->Add(m_match_ratio_card, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
    }

    // ======== Gradient Effect Card: 混色效果 (shown in gradient mode) ========
    {
        m_gradient_effect_card = new StaticBox(m_form_column, wxID_ANY, wxDefaultPosition,
                                                wxDefaultSize, wxBORDER_NONE);
        m_gradient_effect_card->SetBorderWidth(0);
        m_gradient_effect_card_sizer = new wxBoxSizer(wxVERTICAL);

        // Use the FS gradient selector title and styling.
        auto* effect_title = new wxStaticText(m_gradient_effect_card, wxID_ANY, _L("Select Gradient"));
        effect_title->SetFont(Label::Body_14);
        effect_title->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        effect_title->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        auto* effect_title_row = new wxBoxSizer(wxHORIZONTAL);
        effect_title_row->Add(effect_title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        m_gradient_effect_card_sizer->Add(effect_title_row, 0, wxTOP | wxLEFT | wxRIGHT, FromDIP(16));
        m_gradient_effect_card_sizer->AddSpacer(FromDIP(8));

        std::vector<wxString> filament_names;
        for (int i = 0; i < int(m_filament_colours.size()); ++i)
            filament_names.push_back(filament_label(i));
        m_gradient_stops = new MixedGradientStops(
            m_gradient_effect_card, *effect_title_row, [this] { return gradient_editor_entry(); },
            build_mixed_filament_display_context(m_filament_colours),
            [this](const std::vector<float>& positions) {
                m_result.gradient_stop_positions = positions;
                if (m_preview_panel)
                    m_preview_panel->Refresh();
            },
            [this](const std::vector<float>& widths) {
                m_result.gradient_solid_widths = widths;
                if (m_preview_panel)
                    m_preview_panel->Refresh();
            },
            std::move(filament_names),
            [this](size_t slot, int filament_index) {
                // The stop editor displays the reversed order for legacy
                // gradients whose saved direction runs from B to A.
                if (m_gradient_direction != 0 && slot < m_filament_rows.size())
                    slot = m_filament_rows.size() - 1 - slot;
                on_filament_selection_changed(slot, filament_index);
            },
            [this](int gap) {
                m_result.gradient_min_stop_gap = gap;
            });
        // The editor insets its bar by 12 so the end stops' circles fit; a 4 margin here puts
        // the bar and the fields on the card's 16 content edge, in line with the title.
        m_gradient_effect_card_sizer->Add(m_gradient_stops, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(4));
        m_gradient_effect_card_sizer->AddSpacer(FromDIP(4));

        m_gradient_preview = preview_group();
        m_preview_panel = preview_surface(m_gradient_preview);
        preview_caption(m_gradient_preview, _L("Effect Preview"));
        preview_switch(m_preview_panel, m_gradient_layer_preview);
        m_preview_panel->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(m_preview_panel);
            clip_rounded_preview(dc, m_preview_panel);
            const wxSize sz = m_preview_panel->GetClientSize();
            if (sz.x <= 0 || sz.y <= 0)
                return;
            if (m_current_mode == MODE_GRADIENT && m_filament_rows.size() >= 2) {
                const auto entry   = gradient_editor_entry();
                const auto context = build_mixed_filament_display_context(m_filament_colours);
                std::vector<unsigned int> layered_ids(sz.y, 0);
                const double cycle_height = context.preview_settings.gradient_cycle_height;
                if (m_gradient_layer_preview && std::isfinite(cycle_height)) {
                    // Render the physical passes with the same layer-height limits used by slicing.
                    const double nominal = std::max(0.01, cycle_height);
                    const double preview_height = std::max(1.0, double(sz.y) / 12.0) * nominal;
                    unsigned int previous = 0;
                    for (double z = 0.0; std::isfinite(preview_height) && z < preview_height - EPSILON;) {
                        const double before = z;
                        const double progress = std::min(1.0, (z + 0.5 * std::min(nominal, preview_height - z)) / preview_height);
                        const auto sample = sample_mixed_gradient_local_z(entry, context.num_physical, progress,
                            context.preview_settings.gradient_middle_window, nominal, context.preview_settings.nozzle_min_layer_heights,
                            context.preview_settings.nozzle_max_layer_heights);
                        std::pair<unsigned int, double> passes[] = {
                            {sample.mix.component_b, sample.height_b}, {sample.mix.component_a, sample.height_a}};
                        if (previous == sample.mix.component_b && sample.mix.component_a != sample.mix.component_b)
                            std::swap(passes[0], passes[1]);
                        for (const auto& pass : passes) {
                            if (!std::isfinite(pass.second) || pass.second <= EPSILON)
                                continue;
                            const double end = std::min(preview_height, z + pass.second);
                            const int first = std::clamp(int(std::lround(z / preview_height * sz.y)), 0, sz.y);
                            const int last = std::clamp(int(std::lround(end / preview_height * sz.y)), 0, sz.y);
                            std::fill(layered_ids.begin() + sz.y - last, layered_ids.begin() + sz.y - first, pass.first);
                            z = end;
                            previous = pass.first;
                        }
                        if (z <= before)
                            break;
                    }
                }
                for (int y = 0; y < sz.y; ++y) {
                    const unsigned int layer_id = layered_ids[y];
                    const double t = sz.y > 1 ? 1.0 - double(y) / (sz.y - 1) : 0.5;
                    const wxColour color = layer_id > 0 && layer_id <= m_filament_colours.size()
                        ? parse_mixed_color(m_filament_colours[layer_id - 1])
                        : parse_mixed_color(mixed_gradient_display_color(entry, context, t));
                    dc.SetPen(wxPen(color));
                    dc.DrawLine(0, y, sz.x, y);
                }
            } else {
                dc.SetBackground(wxBrush(parse_mixed_color(compute_preview_color())));
                dc.Clear();
            }
        });
        m_gradient_effect_card_sizer->AddSpacer(FromDIP(12));

        m_gradient_effect_card->SetSizer(m_gradient_effect_card_sizer);
        m_gradient_effect_card->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& evt) { this->SetFocus(); evt.Skip(); });
        forms->Add(m_gradient_effect_card, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
    }

    m_match_panel = new MixedColorMatchPanel(m_scrolled_content, m_filament_colours, wxColour("#26A69A"), true);
    m_match_panel->Hide();

    // ======== Card: Cycle Pattern ========
    {
        m_cycle_card = new StaticBox(m_form_column, wxID_ANY, wxDefaultPosition,
                                      wxDefaultSize, wxBORDER_NONE);
        m_cycle_card->SetBorderWidth(0);
        m_cycle_card_sizer = new wxBoxSizer(wxVERTICAL);

        // Title
        auto* cycle_title = new wxStaticText(m_cycle_card, wxID_ANY, _L("Filaments"));
        cycle_title->SetFont(Label::Body_14);
        cycle_title->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        cycle_title->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_cycle_card_sizer->Add(cycle_title, 0, wxALL, FromDIP(16));

        // Filament quick buttons (20×20 badges, wrapping)
        {
            MixedFilamentDisplayContext ctx;
            ctx.num_physical = m_filament_colours.size();
            ctx.physical_colors = m_filament_colours;

            auto* btn_row = new wxWrapSizer(wxHORIZONTAL);
            for (int fid = 0; fid < (int)m_filament_colours.size(); ++fid) {
                MixedFilament mf;
                mf.display_color = m_filament_colours[fid];
                mf.custom = true;

                auto* badge = new MixedFilamentBadge(m_cycle_card, wxID_ANY, fid + 1, mf, ctx, true, 20);
                badge->SetToolTip(wxString::Format(_L("Append filament %d to pattern"), fid + 1));
                badge->Bind(wxEVT_BUTTON, [this, fid](wxCommandEvent&) {
                    if (m_pattern_ctrl) {
                        if (fid + 1 >= 10) {
                            m_pattern_ctrl->AppendText(wxString::Format("[%d]", fid + 1));
                        } else {
                            m_pattern_ctrl->AppendText(wxString::Format("%d", fid + 1));
                        }
                    }
                });
                btn_row->Add(badge, 0, wxRIGHT | wxBOTTOM, FromDIP(8));
                m_pattern_quick_buttons.push_back(badge);
            }
            m_cycle_card_sizer->Add(btn_row, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
            m_cycle_card_sizer->AddSpacer(FromDIP(12));
        }

        {
            auto* label = new wxStaticText(m_cycle_card, wxID_ANY, _L("Cycle Pattern"));
            label->SetFont(Label::Body_14);
            MFDTheme::apply_text(label);
            m_cycle_card_sizer->Add(label, 0, wxLEFT | wxRIGHT, FromDIP(16));
            m_cycle_card_sizer->AddSpacer(FromDIP(8));
            auto* help = description(m_cycle_card,
                _L("Click a filament above or enter its number below. Use square brackets for filament numbers above 9."),
                content_background);
            m_cycle_card_sizer->Add(help, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
            m_cycle_card_sizer->AddSpacer(FromDIP(8));

            const std::string init_pattern = MixedFilamentManager::normalize_manual_pattern(
                m_current_mode == MODE_CYCLE ? m_result.manual_pattern : std::string());
            // StaticBox wrapper for exact #F0F0F0 border color
            auto* input_wrapper = new StaticBox(m_cycle_card, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
            input_wrapper->SetCornerRadius(FromDIP(4));
            input_wrapper->SetBorderWidth(FromDIP(1));
            input_wrapper->SetBorderColor(
                StateColor(std::pair(wxColour("#F0F0F0"), (int)StateColor::Normal)));
            input_wrapper->SetBackgroundColor(
                StateColor(std::pair(wxColour("#FFFFFF"), (int)StateColor::Normal)));
            auto* wrapper_sizer = new wxBoxSizer(wxHORIZONTAL);
            m_pattern_ctrl = new wxTextCtrl(input_wrapper, wxID_ANY,
                                            from_u8(init_pattern.empty() ? "12" : init_pattern),
                                            wxDefaultPosition, wxDefaultSize,
                                            wxTE_PROCESS_ENTER | wxBORDER_NONE);
            m_pattern_ctrl->SetFont(Label::Body_14);
            m_pattern_ctrl->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
            m_pattern_ctrl->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
            m_pattern_ctrl->SetMargins(FromDIP(8), FromDIP(8));
            input_wrapper->SetMinSize(FromDIP(wxSize(293, 34)));
            wrapper_sizer->Add(m_pattern_ctrl, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(1));
            input_wrapper->SetSizer(wrapper_sizer);
            m_pattern_ctrl->SetToolTip(_L("Allowed Input: Only digits, square brackets ([ and ]), and commas (,)."));
            m_pattern_ctrl->SetMaxLength(512);

            m_pattern_ctrl->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& event) {
                if (m_current_mode == MODE_CYCLE)
                    validate_cycle_pattern();
                event.Skip();
            });
            m_pattern_ctrl->Bind(wxEVT_TEXT, [this](wxCommandEvent&) {
                if (m_current_mode == MODE_CYCLE)
                    validate_cycle_pattern(false);
            });
            m_pattern_ctrl->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) {
                validate_cycle_pattern();
            });
            m_cycle_card_sizer->Add(input_wrapper, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
        }

        m_cycle_card_sizer->AddSpacer(FromDIP(16));
        m_cycle_preview = preview_group();
        m_cycle_preview_surface = effect_preview(m_cycle_preview, m_cycle_layer_preview);

        // Legend panel (dynamic swatches + percentage labels)
        m_cycle_legend_panel = new wxPanel(m_cycle_card, wxID_ANY, wxDefaultPosition, wxDefaultSize);
        m_cycle_legend_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        m_cycle_legend_sizer = new wxFlexGridSizer(5, FromDIP(12), FromDIP(6));
        m_cycle_legend_panel->SetSizer(m_cycle_legend_sizer);
        m_cycle_card_sizer->Add(m_cycle_legend_panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));

        m_cycle_card->SetSizer(m_cycle_card_sizer);
        m_cycle_card->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& evt) { this->SetFocus(); evt.Skip(); });
        forms->Add(m_cycle_card, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
    }

    // ======== Card C: Recommended Swatches ========
    {
        const wxColour swatch_fill("#F4F4F4");
        const auto swatch_background = StateColor::darkModeColorFor(swatch_fill);
        m_swatch_card = new StaticBox(m_scrolled_content, wxID_ANY, wxDefaultPosition,
                                       wxDefaultSize, wxBORDER_NONE);
        m_swatch_card->SetCornerRadius(FromDIP(16));
        m_swatch_card->SetBackgroundColor(StateColor(swatch_fill));
        MFDTheme::apply_window(m_swatch_card, content_background);
        m_swatch_card->SetMinSize(wxSize(FromDIP(306), -1));
        m_swatch_card->SetBorderWidth(0);
        m_swatch_card_sizer = new wxBoxSizer(wxVERTICAL);

        auto* swatch_title = new wxStaticText(m_swatch_card, wxID_ANY, _L("Mixing Recommendations"));
        swatch_title->SetFont(Label::Body_14);
        MFDTheme::apply_text(swatch_title, MFDTheme::primary_text(), swatch_background);
        m_swatch_card_sizer->Add(swatch_title, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
        m_swatch_card_sizer->AddSpacer(FromDIP(8));
        auto* swatch_help = description(m_swatch_card, _L("Recommendations are calculated from the filaments in your list."),
                                        swatch_background);
        m_swatch_card_sizer->Add(swatch_help, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
        m_swatch_card_sizer->AddSpacer(FromDIP(8));
        auto* line = new wxPanel(m_swatch_card);
        line->SetMinSize(wxSize(-1, FromDIP(1)));
        MFDTheme::apply_window(line, MFDTheme::divider());
        m_swatch_card_sizer->Add(line, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
        m_swatch_card_sizer->AddSpacer(FromDIP(10));

        m_swatch_grid_panel = new MixedSwatchGrid(m_swatch_card);
        MFDTheme::apply_window(m_swatch_grid_panel, swatch_background);
        build_swatch_grid();
        m_swatch_card_sizer->Add(m_swatch_grid_panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));

        m_swatch_card->SetSizer(m_swatch_card_sizer);
        m_swatch_card->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& evt) { this->SetFocus(); evt.Skip(); });
        m_swatch_card->Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
            event.Skip();
            // Clear the prior card bounds when the scroller gains or loses a scrollbar.
            m_scrolled_content->Refresh();
        });
        m_pane_columns->Add(m_swatch_card, 0, wxEXPAND);
    }

    forms->Add(m_error_panel, 0, wxEXPAND);
    forms->Add(m_warning_panel, 0, wxEXPAND);
    m_scrolled_content->SetSizer(scroll_sizer);
    top_sizer->Add(m_scrolled_content, 1, wxEXPAND);

    // ---- Confirmation actions ----
    {
        auto* btn_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        btn_panel->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));

        auto* panel_sizer = new wxBoxSizer(wxVERTICAL);

        auto* btn_sizer = new wxBoxSizer(wxHORIZONTAL);

        m_btn_cancel  = new Button(btn_panel, _L("Cancel"));
        m_btn_cancel->SetCornerRadius(FromDIP(4));
        m_btn_cancel->SetBorderWidth(FromDIP(1));
        m_btn_cancel->SetBorderColorNormal(wxColour("#D1D5DC"));
        m_btn_cancel->SetBackgroundColorNormal(wxColour("#FFFFFF"));
        m_btn_cancel->SetTextColorNormal(wxColour("#242424"));

        m_btn_confirm = new Button(btn_panel, _L("Confirm"));
        m_btn_confirm->SetCornerRadius(FromDIP(4));
        m_btn_confirm->SetBorderWidth(0);
        m_btn_confirm->SetBackgroundColor(StateColor(
            std::pair(wxColour("#DFDFDF"), (int)StateColor::Disabled),
            std::pair(wxColour("#019687"), (int)StateColor::Normal)));
        m_btn_confirm->SetTextColor(StateColor(
            std::pair(wxColour("#6B6A6A"), (int)StateColor::Disabled),
            std::pair(wxColour("#FEFEFE"), (int)StateColor::Normal)));

        m_btn_cancel->SetMinSize(FromDIP(wxSize(ACTION_WIDTH, ACTION_HEIGHT)));
        m_btn_confirm->SetMinSize(FromDIP(wxSize(ACTION_WIDTH, ACTION_HEIGHT)));
        btn_sizer->AddStretchSpacer();
        btn_sizer->Add(m_btn_cancel, 0, wxRIGHT, FromDIP(8));
        btn_sizer->Add(m_btn_confirm, 0);
        panel_sizer->Add(btn_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(PAGE_INSET));

        panel_sizer->AddSpacer(FromDIP(24));

        btn_panel->SetSizer(panel_sizer);
        top_sizer->Add(btn_panel, 0, wxEXPAND);
    }

    SetSizer(top_sizer);
    Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
        event.Skip();
        layout_content();
    });
    fit_to_display();

    // Initialize match state before rebuild (avoids gradient/tri flicker)
    on_mode_changed(m_current_mode);

    rebuild_filament_rows();
    update_compatibility_warning();

    // Bind slider events
    m_gradient_selector->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) {
        int val = m_gradient_selector->value();
        update_legend_text();
        if (m_preview_panel) m_preview_panel->Refresh();
        if (m_ratio_preview_surface) m_ratio_preview_surface->Refresh();
        update_compatibility_warning();
    });

    // --- Match-mode event wiring (does not affect ratio/cycle/gradient) ---
    if (m_match_panel) {
        m_match_panel->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) {
            auto recipe = m_match_panel->selected_recipe();
            m_match_search_valid = recipe.valid;
            m_match_result_adjusted = false;
            refresh_match_reset();
            if (!recipe.valid) {
                if (m_current_mode == MODE_MATCH) {
                    update_ratio_or_tri_visibility();
                    update_compatibility_warning();
                }
                return;
            }

            int num_physical = (int)m_filament_colours.size();
            auto weights = expand_color_match_recipe_weights(recipe, num_physical);

            std::vector<std::pair<int, int>> sorted;
            for (int i = 0; i < (int)weights.size(); ++i)
                if (weights[i] > 0) sorted.push_back({i, weights[i]});
            std::sort(sorted.begin(), sorted.end(),
                      [](auto& a, auto& b) { return a.second > b.second; });

            // Use actual recipe filaments (no padding) — visibility switches based on count
            if ((int)sorted.size() >= 3) {
                sorted.resize(3);
                m_match_tri_indices = {sorted[0].first, sorted[1].first, sorted[2].first};
                int total = sorted[0].second + sorted[1].second + sorted[2].second;
                if (total > 0) {
                    m_match_tri_wx = sorted[0].second / (double)total;
                    m_match_tri_wy = sorted[1].second / (double)total;
                    m_match_tri_wz = sorted[2].second / (double)total;
                }
                m_match_tri_weights = {m_match_tri_wx, m_match_tri_wy, m_match_tri_wz};
            } else if ((int)sorted.size() >= 2) {
                m_match_tri_indices = {sorted[0].first, sorted[1].first};
                if (m_match_gradient_selector) {
                    const int total = sorted[0].second + sorted[1].second;
                    const int b_pct = (total > 0) ? (sorted[1].second * 100 / total) : 50;
                    m_match_gradient_selector->set_value(b_pct);
                }
                m_match_tri_wx = sorted[0].second / 100.0;
                m_match_tri_wy = sorted[1].second / 100.0;
                m_match_tri_weights = {m_match_tri_wx, m_match_tri_wy};
            }

            if (m_match_gradient_selector && m_match_tri_indices.size() >= 2) {
                int ia = std::max(0, std::min(m_match_tri_indices[0], (int)m_filament_colours.size() - 1));
                int ib = std::max(0, std::min(m_match_tri_indices[1], (int)m_filament_colours.size() - 1));
                m_match_gradient_selector->set_colors(
                    parse_mixed_color(m_filament_colours[ia]),
                    parse_mixed_color(m_filament_colours[ib]));
            }

            rebuild_match_legend();
            if (m_current_mode != MODE_MATCH) return;
            build_swatch_grid();
            update_ratio_or_tri_visibility();  // switch gradient/tri based on recipe filament count
            if (m_match_tri_picker)  m_match_tri_picker->Refresh();
            if (m_match_blend_panel) m_match_blend_panel->Refresh();
            update_compatibility_warning();
        });
    }

    // --- End of match-mode event wiring ---

    m_btn_cancel->Bind(wxEVT_BUTTON,  [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    m_btn_confirm->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_current_mode == MODE_CYCLE)
            validate_cycle_pattern();
        else
            update_compatibility_warning();
        if (!m_btn_confirm->IsEnabled()) return;
        collect_result();
        EndModal(wxID_OK);
    });

    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { EndModal(wxID_CANCEL); });

    layout_content();
    CentreOnParent();
    m_scrolled_content->Scroll(0, 0);
}

// ---------------------------------------------------------------------------
// Barycentric triangle utilities
// ---------------------------------------------------------------------------

struct TriPt { double x, y; };

static double tri_area2(TriPt a, TriPt b, TriPt c)
{
    return (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
}

static void tri_bary(TriPt p, TriPt v0, TriPt v1, TriPt v2,
                     double& w0, double& w1, double& w2)
{
    double total = tri_area2(v0, v1, v2);
    if (std::abs(total) < 1e-9) { w0 = w1 = w2 = 1.0 / 3.0; return; }
    w0 = tri_area2(p, v1, v2) / total;
    w1 = tri_area2(v0, p, v2) / total;
    w2 = 1.0 - w0 - w1;
}

static TriPt tri_clamp_pt(TriPt p, TriPt v0, TriPt v1, TriPt v2)
{
    double w0, w1, w2;
    tri_bary(p, v0, v1, v2, w0, w1, w2);
    return { w0 * v0.x + w1 * v1.x + w2 * v2.x,
             w0 * v0.y + w1 * v1.y + w2 * v2.y };
}

// The color field of a triangle picker with corners v0..v2 blending c0..c2, on the card
// background. Rendered into `cache` only when the size, the background or the blend inputs
// differ from what the cache holds; every other paint (scrolling into view, dragging the
// selection) reuses the bitmap. The result is invalid while the panel has no size.
static const wxBitmap& tri_gradient_bitmap(MixedTriGradientCache& cache, const wxSize& size, TriPt v0, TriPt v1, TriPt v2,
                                           const wxColour& c0, const wxColour& c1, const wxColour& c2)
{
    const wxColour    bg  = StateColor::darkModeColorFor(wxColour("#FFFFFF"));
    const std::string key = blend_preview_key({c0, c1, c2});
    if (cache.bitmap.IsOk() && cache.size == size && cache.background == bg && cache.blend_key == key)
        return cache.bitmap;

    cache.bitmap = wxBitmap();
    const int img_w = size.GetWidth();
    const int img_h = size.GetHeight();
    if (img_w <= 0 || img_h <= 0)
        return cache.bitmap;

    // Create image for gradient rendering (more efficient than DrawPoint)
    wxImage img(img_w, img_h);
    // Fill with background color matching card
    img.SetRGB(wxRect(0, 0, img_w, img_h), bg.Red(), bg.Green(), bg.Blue());
    unsigned char* data = img.GetData();

    const int min_y = (int)std::min({v0.y, v1.y, v2.y});
    const int max_y = (int)std::max({v0.y, v1.y, v2.y});
    const int min_x = (int)std::min({v0.x, v1.x, v2.x});
    const int max_x = (int)std::max({v0.x, v1.x, v2.x});

    // One prediction per whole-percent ratio, shared by every pixel that rounds to it.
    std::vector<wxColour> predicted_colors(101 * 101);
    // Draw gradient only inside triangle
    for (int py = min_y; py <= max_y; ++py) {
        for (int px = min_x; px <= max_x; ++px) {
            TriPt p = {(double)px, (double)py};
            double w0, w1, w2;
            tri_bary(p, v0, v1, v2, w0, w1, w2);
            // Skip points outside triangle (negative barycentric coordinates)
            constexpr double EPSILON = 0.001;
            if (w0 < -EPSILON || w1 < -EPSILON || w2 < -EPSILON) continue;
            if (px < 0 || px >= img_w || py < 0 || py >= img_h) continue;

            const int idx = (py * img_w + px) * 3;
            const int wa        = std::clamp(int(std::lround(w0 * 100.0)), 0, 100);
            const int wb        = std::clamp(int(std::lround(w1 * 100.0)), 0, 100 - wa);
            wxColour& predicted = predicted_colors[wa * 101 + wb];
            if (!predicted.IsOk())
                predicted = blend_preview_colors({c0, c1, c2}, {double(wa), double(wb), double(100 - wa - wb)});
            data[idx]     = predicted.Red();
            data[idx + 1] = predicted.Green();
            data[idx + 2] = predicted.Blue();
        }
    }

    cache.bitmap     = wxBitmap(img);
    cache.size       = size;
    cache.background = bg;
    cache.blend_key  = key;
    return cache.bitmap;
}

// ---------------------------------------------------------------------------

int MixedFilamentDialog::get_filament_index(int row_idx) const
{
    if (row_idx < 0 || row_idx >= (int)m_filament_rows.size()) return 0;
    const auto& row = m_filament_rows[row_idx];
    int cb_idx = row.combo->GetSelection();
    if (cb_idx < 0 || cb_idx >= (int)row.filament_indices.size()) return 0;
    return row.filament_indices[cb_idx];
}

// ---------------------------------------------------------------------------

wxString MixedFilamentDialog::filament_label(int filament_index) const
{
    PresetBundle* preset_bundle = wxGetApp().preset_bundle;
    if (preset_bundle && filament_index >= 0 && filament_index < int(preset_bundle->filament_presets.size())) {
        const Preset* preset = preset_bundle->filaments.find_preset(preset_bundle->filament_presets[filament_index]);
        if (preset)
            return from_u8(preset->label(false));
    }
    return wxString::Format("F%d", filament_index + 1);
}

void MixedFilamentDialog::populate_combo(ComboBox*            cb,
                                         const std::set<int>& exclude_ids,
                                         int                  select_id,
                                         std::vector<int>&    out_filament_indices)
{
    cb->Clear();
    out_filament_indices.clear();

    int select_idx = -1;
    for (int j = 0; j < (int)m_filament_colours.size(); ++j) {
        const bool used = exclude_ids.find(j) != exclude_ids.end();
        if (used && m_current_mode != MODE_GRADIENT)
            continue;
        wxString display_name = filament_label(j);
        if (used)
            display_name += " (" + _L("Switch") + ")";

        wxBitmap* badge_icon = get_extruder_color_icon(m_filament_colours[j], std::to_string(j + 1), FromDIP(20), FromDIP(20));
        cb->Append(display_name, badge_icon ? badge_icon->ConvertToImage() : wxNullImage);

        if (j == select_id) select_idx = out_filament_indices.size();
        out_filament_indices.push_back(j);
    }

    if (select_idx >= 0) cb->SetSelection(select_idx);
}

// ---------------------------------------------------------------------------

void MixedFilamentDialog::refresh_all_combos()
{
    std::vector<int> selections;
    for (size_t i = 0; i < m_filament_rows.size(); ++i)
        selections.push_back(get_filament_index(int(i)));
    rebuild_all_combos_with_selections(selections);
}

void MixedFilamentDialog::rebuild_all_combos_with_selections(const std::vector<int>& selections)
{
    for (size_t i = 0; i < m_filament_rows.size(); ++i) {
        auto& row = m_filament_rows[i];
        std::set<int> used_by_others;
        for (size_t k = 0; k < selections.size(); ++k)
            if (k != i)
                used_by_others.insert(selections[k]);
        row.selected_filament = i < selections.size() ? selections[i] : 0;
        populate_combo(row.combo, used_by_others, row.selected_filament, row.filament_indices);
        update_filament_combo_badge(row.combo, row.selected_filament);
    }
}

void MixedFilamentDialog::on_filament_selection_changed(size_t slot, int filament_index)
{
    if (slot >= m_filament_rows.size() || filament_index < 0 || filament_index >= int(m_filament_colours.size()))
        return;

    // Keep the previous selection independently of the combo, whose selection
    // has already changed by the time its event reaches this handler.
    std::vector<int> selections;
    for (const auto& row : m_filament_rows)
        selections.push_back(row.selected_filament);
    const auto used = std::find(selections.begin(), selections.end(), filament_index);
    if (used != selections.end())
        *used = selections[slot];
    selections[slot] = filament_index;
    rebuild_all_combos_with_selections(selections);
    sync_rows_to_result();
    rebuild_legend();
    update_preview();
    update_compatibility_warning();
}

// ---------------------------------------------------------------------------

void MixedFilamentDialog::update_filament_combo_badge(ComboBox* cb, int filament_idx)
{
    if (!cb || filament_idx < 0 || filament_idx >= (int)m_filament_colours.size()) return;
    if (const auto* badge = get_extruder_color_icon(m_filament_colours[filament_idx],
        std::to_string(filament_idx + 1), FromDIP(20), FromDIP(20)))
        cb->SetIcon(*badge);
    // SetIcon triggers Rescale→messureSize which recalculates height; re-lock to 30
    cb->SetMinSize(wxSize(-1, FromDIP(30)));
    cb->SetMaxSize(wxSize(-1, FromDIP(30)));
}

// ---------------------------------------------------------------------------

void MixedFilamentDialog::rebuild_legend()
{
    if (!m_legend_sizer) return;

    m_legend_sizer->Clear(true);
    m_legend_labels.clear();

    int n = (int)m_filament_rows.size();
    if (n < 2) return;

    // Compute weights
    std::vector<int> weights(n, 0);
    if (n == 2 && m_gradient_selector) {
        int val = m_gradient_selector->value();
        weights[0] = 100 - val;
        weights[1] = val;
    } else if (n == 3) {
        weights[0] = (int)(m_tri_wx * 100 + 0.5);
        weights[1] = (int)(m_tri_wy * 100 + 0.5);
        weights[2] = 100 - weights[0] - weights[1];
        if (weights[2] < 0) weights[2] = 0;
    } else {
        for (int i = 0; i < n; ++i)
            weights[i] = 100 / n;
    }

    MixedFilamentDisplayContext ctx;
    ctx.num_physical = m_filament_colours.size();
    ctx.physical_colors = m_filament_colours;

    for (int i = 0; i < n; ++i) {
        int idx = get_filament_index(i);
        idx = std::max(0, std::min(idx, (int)m_filament_colours.size() - 1));

        // Badge + label pair
        auto* pair = new wxBoxSizer(wxHORIZONTAL);

        MixedFilament mf;
        mf.display_color = m_filament_colours[idx];
        mf.custom = true;
        auto* badge = new MixedFilamentBadge(m_legend_panel, wxID_ANY, idx + 1, mf, ctx, true, 18);
        pair->Add(badge, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));

        auto* lbl = new wxStaticText(m_legend_panel, wxID_ANY, wxString::Format("%d%%", weights[i]));
        lbl->SetFont(Label::Body_12);
        lbl->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        lbl->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        pair->Add(lbl, 0, wxALIGN_CENTER_VERTICAL);
        m_legend_labels.push_back(lbl);

        if (n == 2 && i == 1)
            m_legend_sizer->AddStretchSpacer();
        m_legend_sizer->Add(pair, 0, wxALIGN_CENTER_VERTICAL | (n > 2 ? wxRIGHT : 0), FromDIP(12));
    }

    m_legend_panel->Layout();
}

void MixedFilamentDialog::rebuild_match_legend()
{
    if (!m_match_legend_sizer) return;
    m_match_legend_sizer->Clear(true);
    m_match_legend_labels.clear();
    if (m_match_tri_indices.empty()) return;

    MixedFilamentDisplayContext ctx;
    ctx.num_physical = m_filament_colours.size();
    ctx.physical_colors = m_filament_colours;

    int num_physical = (int)m_filament_colours.size();
    std::vector<int> weights;
    // Always use tri_weights (same source as compute_preview_color / draw_strip)
    for (double w : m_match_tri_weights)
        weights.push_back((int)(w * 100 + 0.5));

    int total = 0;
    for (int w : weights) total += w;
    if (total > 0) {
        for (size_t i = 0; i < weights.size(); ++i)
            weights[i] = weights[i] * 100 / total;
    }

    for (size_t i = 0; i < m_match_tri_indices.size(); ++i) {
        int fid = m_match_tri_indices[i];
        fid = std::max(0, std::min(fid, (int)m_filament_colours.size() - 1));
        auto* pair = new wxBoxSizer(wxHORIZONTAL);
        MixedFilament mf;
        mf.display_color = m_filament_colours[fid];
        mf.custom = true;
        auto* badge = new MixedFilamentBadge(m_match_legend_panel, wxID_ANY, fid + 1, mf, ctx, true, 18);
        pair->Add(badge, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
        int pct = (i < weights.size()) ? weights[i] : 0;
        auto* lbl = new wxStaticText(m_match_legend_panel, wxID_ANY, wxString::Format("%d%%", pct));
        lbl->SetFont(Label::Body_12);
        lbl->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
        lbl->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        pair->Add(lbl, 0, wxALIGN_CENTER_VERTICAL);
        m_match_legend_labels.push_back(lbl);
        if (m_match_tri_indices.size() == 2 && i == 1)
            m_match_legend_sizer->AddStretchSpacer();
        m_match_legend_sizer->Add(pair, 0, wxALIGN_CENTER_VERTICAL | (m_match_tri_indices.size() > 2 ? wxRIGHT : 0), FromDIP(12));
    }
    m_match_legend_panel->Layout();
}

void MixedFilamentDialog::clamp_match_ratio_to_minimum()
{
    if (m_match_tri_indices.empty())
        return;

    if (m_match_tri_indices.size() >= 3) {
        const std::vector<int> constrained = clamp_color_match_weights_to_minimum(
            {int(m_match_tri_wx * 100.0 + 0.5), int(m_match_tri_wy * 100.0 + 0.5), int(m_match_tri_wz * 100.0 + 0.5)}, m_match_min_pct);
        if (constrained.size() < 3)
            return;
        m_match_tri_wx = double(constrained[0]) / 100.0;
        m_match_tri_wy = double(constrained[1]) / 100.0;
        m_match_tri_wz = double(constrained[2]) / 100.0;
        m_match_tri_weights = {m_match_tri_wx, m_match_tri_wy, m_match_tri_wz};
    } else if (m_match_gradient_selector) {
        const int value = m_match_gradient_selector->value();
        m_match_tri_wx = double(100 - value) / 100.0;
        m_match_tri_wy = double(value) / 100.0;
        m_match_tri_weights = {m_match_tri_wx, m_match_tri_wy};
    } else
        return;

    update_match_legend_labels();
    if (m_match_tri_picker) m_match_tri_picker->Refresh();
    if (m_match_blend_panel) m_match_blend_panel->Refresh();
}

void MixedFilamentDialog::update_match_legend_labels()
{
    if (m_match_legend_labels.empty() || m_match_tri_indices.empty()) return;

    std::vector<int> weights;
    int nf = (int)m_match_tri_indices.size();
    if (nf >= 3) {
        weights = {(int)(m_match_tri_wx * 100 + 0.5), (int)(m_match_tri_wy * 100 + 0.5),
                   (int)(m_match_tri_wz * 100 + 0.5)};
    } else {
        for (double w : m_match_tri_weights)
            weights.push_back((int)(w * 100 + 0.5));
    }

    int total = 0;
    for (int w : weights) total += w;
    if (total > 0) {
        for (size_t i = 0; i < weights.size(); ++i)
            weights[i] = weights[i] * 100 / total;
    }

    for (size_t i = 0; i < m_match_legend_labels.size() && i < weights.size(); ++i)
        m_match_legend_labels[i]->SetLabel(wxString::Format("%d%%", weights[i]));
}

// ---------------------------------------------------------------------------

void MixedFilamentDialog::update_legend_text()
{
    if (m_legend_labels.empty()) return;

    int n = (int)m_filament_rows.size();
    if ((int)m_legend_labels.size() != n) return;

    // Compute weights (same logic as rebuild_legend, no widget recreation)
    std::vector<int> weights(n, 0);
    if (n == 2 && m_gradient_selector) {
        int val = m_gradient_selector->value();
        weights[0] = 100 - val;
        weights[1] = val;
    } else if (n == 3) {
        weights[0] = (int)(m_tri_wx * 100 + 0.5);
        weights[1] = (int)(m_tri_wy * 100 + 0.5);
        weights[2] = 100 - weights[0] - weights[1];
        if (weights[2] < 0) weights[2] = 0;
    } else {
        for (int i = 0; i < n; ++i)
            weights[i] = 100 / n;
    }

    for (int i = 0; i < n; ++i)
        m_legend_labels[i]->SetLabel(wxString::Format("%d%%", weights[i]));
}

// ---------------------------------------------------------------------------

void MixedFilamentDialog::rebuild_filament_rows()
{
    m_filament_rows_sizer->Clear(true);
    m_filament_rows.clear();
    if (m_filament_colours.size() < 2)
        return;

    const int max_idx = std::max(0, (int)m_filament_colours.size() - 1);
    std::vector<int> sels;

    // Decode gradient_component_ids (supports both legacy single-char and extended /-separated formats)
    std::vector<unsigned int> decoded_ids = MixedFilamentManager::decode_gradient_component_ids(m_result.gradient_component_ids);

    // Detect "all-ids" format (match recipe): gradient_component_ids contains
    // component_a as its first entry, meaning all filaments are listed there.
    const bool all_ids_format = !decoded_ids.empty() &&
        decoded_ids[0] == m_result.component_a;

    if (all_ids_format) {
        for (unsigned int id : decoded_ids)
            sels.push_back(std::clamp(int(id - 1), 0, max_idx));
    } else {
        sels.push_back(std::clamp((int)m_result.component_a - 1, 0, max_idx));
        sels.push_back(std::clamp((int)m_result.component_b - 1, 0, max_idx));
        for (unsigned int id : decoded_ids) {
            sels.push_back(std::clamp(int(id - 1), 0, max_idx));
        }
    }

    int count = (int)sels.size();
    count     = std::max(2, std::min(count, max_filaments_for_mode(m_current_mode)));

    for (int i = 0; i < count; ++i) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);

        auto* row_lbl = new wxStaticText(m_filament_rows_panel, wxID_ANY, wxString::Format(_L("Filament %d"), i + 1));
        row_lbl->SetFont(Label::Body_12);
        row_lbl->SetMinSize(wxSize(std::max(FromDIP(58), row_lbl->GetBestSize().x), -1));
        MFDTheme::apply_text(row_lbl, MFDTheme::secondary_text());
        row->Add(row_lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));

        // Note: sw (color swatch panel) is kept for internal state tracking but hidden
        // The color is now shown inside the ComboBox via get_extruder_color_icon
        auto* sw = new wxPanel(m_filament_rows_panel, wxID_ANY, wxDefaultPosition,
                               wxSize(FromDIP(SWATCH_SIZE), FromDIP(SWATCH_SIZE)));
        sw->SetMinSize(wxSize(FromDIP(SWATCH_SIZE), FromDIP(SWATCH_SIZE)));
        sw->SetBackgroundStyle(wxBG_STYLE_PAINT);
        sw->Hide();  // Hide the external swatch, color is shown in ComboBox

        auto* cb = new ComboBox(m_filament_rows_panel, wxID_ANY, wxEmptyString,
                                wxDefaultPosition, wxSize(FromDIP(200), FromDIP(30)),
                                0, nullptr, wxCB_READONLY);
        cb->SetTextLabel(wxString(wxUniChar(0x2304)));
        cb->SetLabelColor(StateColor(wxColour("#8F8F8F")));
        cb->SetCornerRadius(FromDIP(4));
        cb->SetMinSize(wxSize(-1, FromDIP(30)));
        cb->SetMaxSize(wxSize(-1, FromDIP(30)));

        // Build set of filaments already used by other rows (based on sels array)
        std::set<int> used_by_others;
        for (int k = 0; k < count; ++k) {
            if (k != i && k < (int)sels.size())
                used_by_others.insert(sels[k]);
        }

        int sel = (i < (int)sels.size()) ? sels[i] : i;
        sel = std::max(0, std::min(sel, (int)m_filament_colours.size() - 1));

        FilamentRow fr;
        fr.swatch = sw;
        fr.combo = cb;
        fr.selected_filament = sel;

        populate_combo(cb, used_by_others, sel, fr.filament_indices);

        wxColour init_col = parse_mixed_color(m_filament_colours[sel]);
        sw->Bind(wxEVT_PAINT, [sw, init_col](wxPaintEvent&) mutable {
            wxAutoBufferedPaintDC dc(sw);
            dc.SetBackground(wxBrush(init_col));
            dc.Clear();
        });

        // Add to m_filament_rows before binding so we can use row index
        m_filament_rows.push_back(fr);
        int row_idx = (int)m_filament_rows.size() - 1;

        cb->Bind(wxEVT_COMBOBOX, [this, row_idx](wxCommandEvent&) {
            if (m_current_mode == MODE_GRADIENT) {
                on_filament_selection_changed(row_idx, get_filament_index(row_idx));
                return;
            }
            sync_rows_to_result();
            refresh_all_combos();
            rebuild_legend();
            if (m_tri_picker)
                m_tri_picker->Refresh();
            update_preview();
            update_compatibility_warning();
        });

        row->Add(cb, 1, wxEXPAND);

        m_filament_rows_sizer->Add(row, 0, wxEXPAND | (i < count - 1 ? wxBOTTOM : 0), FromDIP(12));
    }

    m_filament_rows_panel->Layout();
    update_ratio_or_tri_visibility();
    rebuild_legend();

    if (m_swatch_grid_panel)
        build_swatch_grid();

    // Refresh card containers so backgrounds repaint after child changes
    if (m_filament_card) {
        m_filament_card->Layout();
        m_filament_card->Refresh();
    }
    if (m_ratio_card) {
        m_ratio_card->Layout();
        m_ratio_card->Refresh();
    }

    // Restore the leading badge after populating the new combos.
    for (size_t i = 0; i < m_filament_rows.size(); ++i)
        update_filament_combo_badge(m_filament_rows[i].combo, get_filament_index((int)i));

    update_preview();
}

void MixedFilamentDialog::build_tri_picker(wxWindow* parent)
{
    if (!parent) parent = this;
    static constexpr int TRI_SIZE = 160;
    m_tri_picker = new wxPanel(parent, wxID_ANY, wxDefaultPosition,
                               wxSize(FromDIP(TRI_SIZE), FromDIP(TRI_SIZE)));
    m_tri_picker->SetMinSize(wxSize(FromDIP(TRI_SIZE), FromDIP(TRI_SIZE)));
    m_tri_picker->SetBackgroundStyle(wxBG_STYLE_PAINT);

    auto get_verts = [this]() -> std::tuple<TriPt, TriPt, TriPt> {
        wxSize sz = m_tri_picker->GetClientSize();
        double pw = sz.GetWidth(), ph = sz.GetHeight();
        double margin = FromDIP(3);
        double side = std::min(pw, ph) - 2 * margin;
        double tri_h = side * std::sqrt(3.0) / 2.0;
        double cx = pw / 2.0;
        double top_y = (ph - tri_h) / 2.0;
        double bot_y = top_y + tri_h;
        return { {cx, top_y}, {cx - side / 2.0, bot_y}, {cx + side / 2.0, bot_y} };
    };

    auto safe_col = [&](int row) -> wxColour {
        if (row >= (int)m_filament_rows.size()) return wxColour(128,128,128);
        int s = get_filament_index(row);
        s = std::max(0, std::min(s, (int)m_filament_colours.size()-1));
        return parse_mixed_color(m_filament_colours[s]);
    };

    m_tri_picker->Bind(wxEVT_PAINT, [this, get_verts, safe_col](wxPaintEvent&) {
        wxBufferedPaintDC dc(m_tri_picker);
        wxSize sz = m_tri_picker->GetClientSize();
        auto [v0, v1, v2] = get_verts();

        wxColour c0 = safe_col(0), c1 = safe_col(1), c2 = safe_col(2);

        // Draw the color field, rendered only when its inputs changed
        const wxBitmap& bmp = tri_gradient_bitmap(m_tri_cache, sz, v0, v1, v2, c0, c1, c2);
        if (bmp.IsOk())
            dc.DrawBitmap(bmp, 0, 0);

        // Draw triangle outline (#D9D9D9 per Figma)
        wxPoint pts[3] = {{(int)v0.x, (int)v0.y}, {(int)v1.x, (int)v1.y}, {(int)v2.x, (int)v2.y}};
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#D9D9D9")), 1));
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.DrawPolygon(3, pts);

        // Draw colored circles at each vertex (6×6, #D9D9D9 border per Figma)
        const int dot_r = FromDIP(3);
        wxPen dot_border(StateColor::darkModeColorFor(wxColour("#D9D9D9")), 1);
        dc.SetPen(dot_border);
        dc.SetBrush(wxBrush(c0));
        dc.DrawCircle(wxPoint((int)v0.x, (int)v0.y), dot_r);
        dc.SetBrush(wxBrush(c1));
        dc.DrawCircle(wxPoint((int)v1.x, (int)v1.y), dot_r);
        dc.SetBrush(wxBrush(c2));
        dc.DrawCircle(wxPoint((int)v2.x, (int)v2.y), dot_r);

        // Draw selection circle (transparent fill, white border per Figma)
        double hx = m_tri_wx*v0.x + m_tri_wy*v1.x + m_tri_wz*v2.x;
        double hy = m_tri_wx*v0.y + m_tri_wy*v1.y + m_tri_wz*v2.y;
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#FFFFFF")), 1));
        dc.DrawCircle((int)hx, (int)hy, FromDIP(5));

    });

    auto handle_mouse = [this, get_verts](wxMouseEvent& e, bool is_down) {
        auto [v0, v1, v2] = get_verts();
        TriPt p = {(double)e.GetX(), (double)e.GetY()};
        if (is_down) {
            m_tri_dragging = true;
            if (!m_tri_picker->HasCapture()) m_tri_picker->CaptureMouse();
        }
        if (!m_tri_dragging) return;
        TriPt clamped = tri_clamp_pt(p, v0, v1, v2);
        tri_bary(clamped, v0, v1, v2, m_tri_wx, m_tri_wy, m_tri_wz);
        // Clamp each weight to be at least 10% and at most 90%, iterate to renormalize
        constexpr double MIN_WEIGHT = 0.10;
        constexpr double MAX_WEIGHT = 0.90;
        for (int i = 0; i < 4; ++i) {
            m_tri_wx = std::clamp(m_tri_wx, MIN_WEIGHT, MAX_WEIGHT);
            m_tri_wy = std::clamp(m_tri_wy, MIN_WEIGHT, MAX_WEIGHT);
            m_tri_wz = std::clamp(m_tri_wz, MIN_WEIGHT, MAX_WEIGHT);
            double sum = m_tri_wx + m_tri_wy + m_tri_wz;
            if (sum > 0) { m_tri_wx /= sum; m_tri_wy /= sum; m_tri_wz /= sum; }
        }
        update_preview();
        m_tri_picker->Refresh();
    };

    m_tri_picker->Bind(wxEVT_LEFT_DOWN, [handle_mouse](wxMouseEvent& e) { handle_mouse(e, true); });
    m_tri_picker->Bind(wxEVT_MOTION,    [handle_mouse](wxMouseEvent& e) { handle_mouse(e, false); });
    m_tri_picker->Bind(wxEVT_LEFT_UP,   [this](wxMouseEvent&) {
        if (m_tri_dragging) {
            m_tri_dragging = false;
            if (m_tri_picker->HasCapture()) m_tri_picker->ReleaseMouse();
            update_compatibility_warning();
        }
    });
    m_tri_picker->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
        m_tri_dragging = false;
    });
}

void MixedFilamentDialog::build_match_tri_picker(wxWindow* parent)
{
    static constexpr int TRI_SIZE = 160;
    m_match_tri_picker = new wxPanel(parent, wxID_ANY, wxDefaultPosition,
                                     wxSize(FromDIP(TRI_SIZE), FromDIP(TRI_SIZE)));
    m_match_tri_picker->SetMinSize(wxSize(FromDIP(TRI_SIZE), FromDIP(TRI_SIZE)));
    m_match_tri_picker->SetBackgroundStyle(wxBG_STYLE_PAINT);

    auto get_verts = [this]() -> std::tuple<TriPt, TriPt, TriPt> {
        wxSize sz = m_match_tri_picker->GetClientSize();
        double pw = sz.GetWidth(), ph = sz.GetHeight();
        double margin = FromDIP(3);
        double side = std::min(pw, ph) - 2 * margin;
        double tri_h = side * std::sqrt(3.0) / 2.0;
        double cx = pw / 2.0;
        double top_y = (ph - tri_h) / 2.0;
        double bot_y = top_y + tri_h;
        return { {cx, top_y}, {cx - side / 2.0, bot_y}, {cx + side / 2.0, bot_y} };
    };

    auto safe_col = [this](int row) -> wxColour {
        if (row >= (int)m_match_tri_indices.size()) return wxColour(128,128,128);
        int s = m_match_tri_indices[row];
        s = std::max(0, std::min(s, (int)m_filament_colours.size()-1));
        return parse_mixed_color(m_filament_colours[s]);
    };

    m_match_tri_picker->Bind(wxEVT_PAINT, [this, get_verts, safe_col](wxPaintEvent&) {
        wxBufferedPaintDC dc(m_match_tri_picker);
        wxSize sz = m_match_tri_picker->GetClientSize();
        auto [v0, v1, v2] = get_verts();
        wxColour c0 = safe_col(0), c1 = safe_col(1), c2 = safe_col(2);

        const wxBitmap& bmp = tri_gradient_bitmap(m_match_tri_cache, sz, v0, v1, v2, c0, c1, c2);
        if (bmp.IsOk())
            dc.DrawBitmap(bmp, 0, 0);

        wxPoint pts[3] = {{(int)v0.x, (int)v0.y}, {(int)v1.x, (int)v1.y}, {(int)v2.x, (int)v2.y}};
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#D9D9D9")), 1));
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.DrawPolygon(3, pts);

        // Colored circles at each vertex (6×6, #D9D9D9 border)
        const int dot_r = FromDIP(3);
        wxPen dot_border(StateColor::darkModeColorFor(wxColour("#D9D9D9")), 1);
        dc.SetPen(dot_border);
        dc.SetBrush(wxBrush(c0));
        dc.DrawCircle(wxPoint((int)v0.x, (int)v0.y), dot_r);
        dc.SetBrush(wxBrush(c1));
        dc.DrawCircle(wxPoint((int)v1.x, (int)v1.y), dot_r);
        dc.SetBrush(wxBrush(c2));
        dc.DrawCircle(wxPoint((int)v2.x, (int)v2.y), dot_r);

        // Selection circle (transparent fill, white border)
        double hx = m_match_tri_wx*v0.x + m_match_tri_wy*v1.x + m_match_tri_wz*v2.x;
        double hy = m_match_tri_wx*v0.y + m_match_tri_wy*v1.y + m_match_tri_wz*v2.y;
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#FFFFFF")), 1));
        dc.DrawCircle((int)hx, (int)hy, FromDIP(5));
    });

    auto handle_mouse = [this, get_verts](wxMouseEvent& e, bool is_down) {
        auto [v0, v1, v2] = get_verts();
        TriPt p = {(double)e.GetX(), (double)e.GetY()};
        if (is_down) { m_match_tri_dragging = true; if (!m_match_tri_picker->HasCapture()) m_match_tri_picker->CaptureMouse(); }
        if (!m_match_tri_dragging) return;
        TriPt clamped = tri_clamp_pt(p, v0, v1, v2);
        tri_bary(clamped, v0, v1, v2, m_match_tri_wx, m_match_tri_wy, m_match_tri_wz);
        {
            const std::vector<int> constrained = clamp_color_match_weights_to_minimum(
                {int(m_match_tri_wx * 100.0 + 0.5), int(m_match_tri_wy * 100.0 + 0.5), int(m_match_tri_wz * 100.0 + 0.5)},
                m_match_min_pct);
            if (constrained.size() >= 3) {
                m_match_tri_wx = double(constrained[0]) / 100.0;
                m_match_tri_wy = double(constrained[1]) / 100.0;
                m_match_tri_wz = double(constrained[2]) / 100.0;
                m_match_tri_weights = {m_match_tri_wx, m_match_tri_wy, m_match_tri_wz};
            }
        }
        update_match_legend_labels();
        if (m_match_blend_panel) m_match_blend_panel->Refresh();
        m_match_tri_picker->Refresh();
        mark_match_adjusted();
    };

    m_match_tri_picker->Bind(wxEVT_LEFT_DOWN, [handle_mouse](wxMouseEvent& e) { handle_mouse(e, true); });
    m_match_tri_picker->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) {
        m_match_tri_dragging = false;
        if (m_match_tri_picker->HasCapture()) m_match_tri_picker->ReleaseMouse();
        update_compatibility_warning();
    });
    m_match_tri_picker->Bind(wxEVT_MOTION, [handle_mouse](wxMouseEvent& e) { handle_mouse(e, false); });
    m_match_tri_picker->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
        m_match_tri_dragging = false;
    });
}

void MixedFilamentDialog::update_ratio_or_tri_visibility()
{
    bool is_ratio_mode = (m_current_mode == MODE_RATIO);
    bool is_cycle_mode = (m_current_mode == MODE_CYCLE);
    bool is_match_mode = (m_current_mode == MODE_MATCH);
    bool is_gradient_mode = (m_current_mode == MODE_GRADIENT);
    int  n             = (int)m_filament_rows.size();
    bool show_slider   = is_ratio_mode && (n == 2);
    bool show_tri      = is_ratio_mode && (n == 3);

    // Card A: Filament Selection card
    bool show_filament_rows = !is_match_mode && !is_cycle_mode;
    if (m_filament_card)      m_filament_card->Show(show_filament_rows);
    if (m_filament_rows_panel) m_filament_rows_panel->Show(show_filament_rows);

    // Card 1: Match input card (match mode only)
    if (m_match_input_card) m_match_input_card->Show(is_match_mode);

    // Card B: Ratio card — shown for both 2-color and 3-color ratio modes
    if (m_ratio_card) {
        bool show_ratio_card = is_ratio_mode && !is_match_mode && !is_gradient_mode;
        m_ratio_card->Show(show_ratio_card);
    }
    // Show/hide gradient bar vs tri-picker within card
    if (m_ratio_gradient_spacer) m_ratio_gradient_spacer->Show(show_slider);
    if (m_gradient_selector)     m_gradient_selector->Show(show_slider);
    if (m_ratio_tri_spacer)      m_ratio_tri_spacer->Show(show_tri);
    if (m_tri_picker)            m_tri_picker->Show(show_tri);
    // Gradient effect card (shown in gradient mode)
    if (m_gradient_effect_card)
        m_gradient_effect_card->Show(is_gradient_mode && !is_match_mode);

    // Match Mix Ratio card (match mode only, separate from ratio card)
    if (m_match_ratio_card) m_match_ratio_card->Show(is_match_mode);
    const bool match_has_result = m_match_search_valid && (!m_match_panel || !m_match_panel->recipe_loading());
    if (is_match_mode) {
        int n_tri = (int)m_match_tri_indices.size();
        bool match_show_slider = match_has_result && n_tri == 2;
        bool match_show_tri    = match_has_result && n_tri >= 3;
        if (m_match_gradient_spacer)   m_match_gradient_spacer->Show(match_show_slider);
        if (m_match_gradient_selector) m_match_gradient_selector->Show(match_show_slider);
        if (m_match_tri_spacer)        m_match_tri_spacer->Show(match_show_tri);
        if (m_match_tri_picker)        m_match_tri_picker->Show(match_show_tri);
        if (m_match_legend_panel)      m_match_legend_panel->Show(match_has_result);
    }

    // Cycle card
    if (m_cycle_card) m_cycle_card->Show(is_cycle_mode);

    m_ratio_preview->Show(is_ratio_mode);
    m_cycle_preview->Show(is_cycle_mode);
    m_gradient_preview->Show(is_gradient_mode);
    m_match_target_preview->Show(is_match_mode);
    m_match_result_preview->Show(is_match_mode && match_has_result);

    // Card C: Swatches card
    bool show_swatches = !is_cycle_mode && (!is_match_mode || match_has_result);
    if (m_swatch_card) m_swatch_card->Show(!is_cycle_mode);
    if (m_swatch_grid_panel) m_swatch_grid_panel->Show(show_swatches);

    // Update add/remove button visibility
    bool can_remove = !is_match_mode && !is_cycle_mode && (n > 2);
    bool show_add   = !is_match_mode && !is_cycle_mode && n < (is_gradient_mode ? 4 : 3);
    bool can_add = n < (int)m_filament_colours.size();
    if (m_btn_remove_filament) m_btn_remove_filament->Show(can_remove);
    if (m_btn_add_filament) {
        m_btn_add_filament->Show(show_add);
        m_btn_add_filament->Enable(can_add);
    }

    // Update filament card title visibility
    if (m_filament_card_title) m_filament_card_title->Show(show_filament_rows);

    const bool show_gradient_swap = is_gradient_mode && (n == 2);
    if (m_btn_swap_gradient_dir)
        m_btn_swap_gradient_dir->Show(show_gradient_swap);

    // Refresh match card layout when gradient/tri picker visibility changes
    if (is_match_mode && m_match_ratio_card) {
        m_match_ratio_card->Layout();
        m_match_ratio_card->Refresh();
        // Force badge panel repaint after re-layout prevents StaticBox bg from covering badges
        if (m_match_input_card) m_match_input_card->Refresh();
        if (m_match_badges_panel) m_match_badges_panel->Refresh();
    }
    layout_content();
}

void MixedFilamentDialog::resize_gradient_ids(int target_count)
{
    int extra = target_count - 2;
    if (extra <= 0) { m_result.gradient_component_ids.clear(); return; }

    // Decode existing gradient IDs
    std::vector<unsigned int> ids = MixedFilamentManager::decode_gradient_component_ids(m_result.gradient_component_ids);

    // Build set of already used filament IDs (1-based)
    std::set<unsigned int> used;
    used.insert(m_result.component_a);
    used.insert(m_result.component_b);
    for (unsigned int id : ids)
        used.insert(id);

    // Find unused filaments for new slots
    while ((int)ids.size() < extra) {
        unsigned int new_filament = 0;
        for (int j = 0; j < (int)m_filament_colours.size(); ++j) {
            unsigned int fid = (unsigned int)(j + 1);
            if (used.find(fid) == used.end()) {
                new_filament = fid;
                used.insert(fid);
                break;
            }
        }
        if (new_filament >= 1)
            ids.push_back(new_filament);
        else
            break;  // No unused filament available, stop filling
    }
    ids.resize((size_t)extra);
    m_result.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(ids);
}

void MixedFilamentDialog::sync_rows_to_result()
{
    if (m_filament_rows.empty()) return;
    int a = get_filament_index(0);
    int b = (m_filament_rows.size() > 1) ? get_filament_index(1) : a;
    m_result.component_a = (unsigned int)(std::max(0, a) + 1);
    m_result.component_b = (unsigned int)(std::max(0, b) + 1);
    std::vector<unsigned int> extra_ids;
    for (int i = 2; i < (int)m_filament_rows.size(); ++i) {
        int s = get_filament_index(i);
        if (s >= 0)
            extra_ids.push_back((unsigned int)(s + 1));
    }
    m_result.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(extra_ids);
}

void MixedFilamentDialog::set_match_target(const wxColour& color)
{
    if (!color.IsOk() || !m_match_panel)
        return;

    m_match_hex_error = false;
    m_match_target_picker->SetBackgroundColour(color);
    m_match_target_picker->Refresh();
    m_match_hex_input->ChangeValue(color.GetAsString(wxC2S_HTML_SYNTAX).Mid(1));
    m_match_hex_wrapper->Refresh();
    m_match_target_changed = true;
    m_match_result_adjusted = false;
    m_match_panel->set_target_color(color);
    refresh_match_reset();
    update_ratio_or_tri_visibility();
    update_compatibility_warning();
}

void MixedFilamentDialog::mark_match_adjusted()
{
    if (m_match_result_adjusted || !m_match_target_changed || !m_match_search_valid ||
        !m_match_panel || m_match_panel->recipe_loading())
        return;
    m_match_result_adjusted = true;
    refresh_match_reset();
}

void MixedFilamentDialog::refresh_match_reset()
{
    const bool show = m_match_result_adjusted && !m_match_hex_error;
    if (!m_match_reset || m_match_reset->IsShown() == show)
        return;
    m_match_reset->Show(show);
    m_match_ratio_card->Layout();
    m_scrolled_content->FitInside();
}

void MixedFilamentDialog::update_compatibility_warning()
{
    if (!m_error_panel || !m_error_text || !m_warning_panel || !m_warning_text || !m_btn_confirm)
        return;

    // Collect all filament IDs referenced by the current mix
    std::vector<unsigned int> fids;
    m_match_hex_error_text->Show(m_current_mode == MODE_MATCH && m_match_hex_error);

    if (m_current_mode == MODE_MATCH) {
        if (m_match_hex_error) {
            m_error_panel->Hide();
            m_warning_panel->Hide();
            m_btn_confirm->Disable();
            layout_content();
            return;
        }
        if (m_match_panel && m_match_panel->recipe_loading()) {
            display_warning(_L("Calculating closest supported mix..."));
            m_btn_confirm->Disable();
            return;
        }
        if (!m_match_search_valid || m_match_tri_indices.size() < 2) {
            set_error(_L("No usable mixing recipe was found."));
            return;
        }
        for (int idx : m_match_tri_indices)
            fids.push_back(static_cast<unsigned int>(idx));
    } else if (m_current_mode == MODE_CYCLE && m_pattern_ctrl) {
        sync_rows_to_result();
        const std::string raw = into_u8(m_pattern_ctrl->GetValue());
        const std::string norm = MixedFilamentManager::normalize_manual_pattern(raw);
        auto parsed = parse_cycle_pattern(norm, (int)m_filament_colours.size());
        for (unsigned int id : parsed.ids) {
            unsigned int idx = id - 1;
            if (std::find(fids.begin(), fids.end(), idx) == fids.end())
                fids.push_back(idx);
        }
    } else {
        sync_rows_to_result();
        if (m_result.component_a >= 1) fids.push_back(m_result.component_a - 1);
        if (m_result.component_b >= 1) fids.push_back(m_result.component_b - 1);
        if (!m_result.gradient_component_ids.empty()) {
            for (unsigned int id : MixedFilamentManager::decode_gradient_component_ids(m_result.gradient_component_ids)) {
                if (id >= 1) fids.push_back(id - 1);
            }
        }
    }

    if (!is_filament_compatible(fids)) {
        if (auto pair = find_incompatible_filament_pair(fids)) {
            set_error(wxString::Format(_L("Filament %d and Filament %d cannot be mixed. Please select filaments of the same type."), pair->first, pair->second));
        } else {
            set_error(_L("Different filament types cannot be mixed. Please correct the settings."));
        }
    } else if (wxString warning_msg = get_ratio_warning_msg(); !warning_msg.empty()) {
        display_warning(warning_msg);
        if (m_btn_confirm) m_btn_confirm->Enable();
    } else if (m_current_mode == MODE_CYCLE && fids.size() == 1) {
        display_warning(_L("Same filament colors cannot produce new colors. Please select different colors for mixing."));
        if (m_btn_confirm) m_btn_confirm->Enable();
    } else if (m_current_mode == MODE_CYCLE && fids.size() > 4) {
        display_warning(_L("Excessive filaments in the mix may affect the result. Please use with caution."));
        if (m_btn_confirm) m_btn_confirm->Enable();
    } else {
        m_error_panel->Hide();
        m_warning_panel->Hide();
        m_btn_confirm->Enable();
    }
    layout_content();
}

void MixedFilamentDialog::display_warning(const wxString& msg)
{
    if (!m_warning_panel || !m_warning_text || !m_error_panel)
        return;
    m_error_panel->Hide();
    m_warning_panel->Show();
    layout_content();
    m_warning_text->SetLabel(msg);
    layout_content();
}

void MixedFilamentDialog::set_error(const wxString& msg)
{
    if (!m_error_panel || !m_error_text || !m_warning_panel)
        return;
    m_warning_panel->Hide();
    m_error_panel->Show();
    layout_content();
    m_error_text->SetLabel(msg);
    if (m_btn_confirm) m_btn_confirm->Disable();
    layout_content();
}

wxString MixedFilamentDialog::get_ratio_warning_msg()
{
    static constexpr double HIGH_RATIO_THRESHOLD = 0.667;

    if (m_filament_rows.empty() || m_filament_colours.empty())
        return wxEmptyString;

    const int num_physical = (int)m_filament_colours.size();
    std::vector<double> ratios(num_physical, 0.0);
    double total = 0.0;

    switch (m_current_mode) {
    case MODE_RATIO:
        if (m_filament_rows.size() == 2 && m_gradient_selector) {
            int val = m_gradient_selector->value();
            int ia = get_filament_index(0);
            int ib = get_filament_index(1);
            if (ia < num_physical) { ratios[ia] = (100.0 - val) / 100.0; total += ratios[ia]; }
            if (ib < num_physical) { ratios[ib] = val / 100.0;        total += ratios[ib]; }
        } else if (m_filament_rows.size() == 3) {
            for (int i = 0; i < 3; ++i) {
                int idx = get_filament_index(i);
                if (idx < num_physical) {
                    double w = (i == 0) ? m_tri_wx : (i == 1) ? m_tri_wy : m_tri_wz;
                    ratios[idx] = w;
                    total += w;
                }
            }
        }
        break;
    case MODE_GRADIENT:
        if (m_filament_rows.size() >= 2) {
            int ia = get_filament_index(0);
            int ib = get_filament_index(1);
            if (ia < num_physical) { ratios[ia] = 0.5; total += 0.5; }
            if (ib < num_physical) { ratios[ib] = 0.5; total += 0.5; }
        }
        break;
    case MODE_MATCH:
        {
            int n_tri = (int)m_match_tri_indices.size();
            if (n_tri == 2) {
                double w0, w1;
                if (m_match_gradient_selector) {
                    int val = m_match_gradient_selector->value();
                    w0 = (100.0 - val) / 100.0;
                    w1 = val / 100.0;
                } else {
                    w0 = m_match_tri_wx;
                    w1 = m_match_tri_wy;
                }
                for (int i = 0; i < 2 && i < n_tri; ++i) {
                    int idx = std::clamp(m_match_tri_indices[i], 0, num_physical - 1);
                    double w = (i == 0) ? w0 : w1;
                    ratios[idx] = w;
                    total += w;
                }
            } else if (n_tri >= 3) {
                for (int i = 0; i < n_tri && i < 3; ++i) {
                    int idx = std::clamp(m_match_tri_indices[i], 0, num_physical - 1);
                    double w = (i == 0) ? m_match_tri_wx : (i == 1) ? m_match_tri_wy : m_match_tri_wz;
                    ratios[idx] = w;
                    total += w;
                }
            }
        }
        break;
    case MODE_CYCLE:
        return wxEmptyString;
    }

    if (total <= 0.0)
        return wxEmptyString;

    double max_ratio = 0.0;
    int    max_idx   = -1;
    for (int i = 0; i < num_physical; ++i) {
        double ratio = ratios[i] / total;
        if (ratio > max_ratio) {
            max_ratio = ratio;
            max_idx   = i;
        }
    }
    if (max_idx >= 0 && max_ratio > HIGH_RATIO_THRESHOLD) {
        return wxString::Format(_L("Filament %d ratio is too high. Mix may be affected."), max_idx + 1);

    }

    return wxEmptyString;
}

std::string MixedFilamentDialog::compute_preview_color()
{
    if (m_filament_colours.empty()) return "#808080";
    if (m_filament_rows.empty() && m_current_mode != MODE_MATCH) return "#808080";

    const auto context = build_mixed_filament_display_context(m_filament_colours);
    if (m_current_mode == MODE_GRADIENT)
        return mixed_gradient_display_color(gradient_editor_entry(), context, 0.5);
    if (m_current_mode == MODE_RATIO || (m_current_mode == MODE_MATCH && !m_match_tri_indices.empty())) {
        std::vector<unsigned int> ids;
        const bool                matching = m_current_mode == MODE_MATCH;
        if (matching) {
            for (int id : m_match_tri_indices)
                ids.push_back(unsigned(std::max(0, id) + 1));
        } else {
            for (size_t i = 0; i < m_filament_rows.size(); ++i)
                ids.push_back(unsigned(std::max(0, get_filament_index(int(i))) + 1));
        }
        if (ids.size() == 2) {
            MixedFilament entry;
            entry.component_a   = ids[0];
            entry.component_b   = ids[1];
            entry.mix_b_percent = matching ? (m_match_gradient_selector ? m_match_gradient_selector->value() : 50) :
                                             (m_gradient_selector ? m_gradient_selector->value() : 50);
            return compute_mixed_filament_display_color(entry, context);
        }
        if (ids.size() == 3) {
            const auto weights = matching ?
                                     std::vector<int>{int(std::lround(10000 * m_match_tri_wx)), int(std::lround(10000 * m_match_tri_wy)),
                                                      int(std::lround(10000 * m_match_tri_wz))} :
                                     std::vector<int>{int(std::lround(10000 * m_tri_wx)), int(std::lround(10000 * m_tri_wy)),
                                                      int(std::lround(10000 * m_tri_wz))};
            return blend_mixed_components(ids, weights, context);
        }
    }

    // Match mode: compute from current tri/gradient weights (during drag or no recipe)
    if (m_current_mode == MODE_MATCH && !m_match_tri_indices.empty()) {
        int nf = (int)m_match_tri_indices.size();
        if (nf == 2 && m_match_gradient_selector) {
            int val = m_match_gradient_selector->value();
            int ia = std::clamp(m_match_tri_indices[0], 0, (int)m_filament_colours.size() - 1);
            int ib = std::clamp(m_match_tri_indices[1], 0, (int)m_filament_colours.size() - 1);
            return MixedFilamentManager::blend_color(m_filament_colours[ia], m_filament_colours[ib], 100 - val, val);
        }
        if (nf >= 3) {
            wxColour c0 = parse_mixed_color(m_filament_colours[std::clamp(m_match_tri_indices[0], 0, (int)m_filament_colours.size() - 1)]);
            wxColour c1 = parse_mixed_color(m_filament_colours[std::clamp(m_match_tri_indices[1], 0, (int)m_filament_colours.size() - 1)]);
            wxColour c2 = parse_mixed_color(m_filament_colours[std::clamp(m_match_tri_indices[2], 0, (int)m_filament_colours.size() - 1)]);
            int r = (int)(c0.Red()*m_match_tri_wx + c1.Red()*m_match_tri_wy + c2.Red()*m_match_tri_wz + 0.5);
            int g = (int)(c0.Green()*m_match_tri_wx + c1.Green()*m_match_tri_wy + c2.Green()*m_match_tri_wz + 0.5);
            int b = (int)(c0.Blue()*m_match_tri_wx + c1.Blue()*m_match_tri_wy + c2.Blue()*m_match_tri_wz + 0.5);
            return wxString::Format("#%02X%02X%02X", std::clamp(r,0,255), std::clamp(g,0,255), std::clamp(b,0,255)).ToStdString();
        }
    }

    int n   = (int)m_filament_rows.size();
    int val = m_gradient_selector ? m_gradient_selector->value() : 50;

    auto safe_idx = [&](int raw) {
        return std::max(0, std::min(raw, (int)m_filament_colours.size() - 1));
    };

    // Cycle mode: blend by pattern frequency using the same logic as Plater.cpp
    if (m_current_mode == MODE_CYCLE && m_pattern_ctrl) {
        const std::string raw = into_u8(m_pattern_ctrl->GetValue());
        const std::string normalized = MixedFilamentManager::normalize_manual_pattern(raw);
        if (!normalized.empty()) {
            const size_t num_physical = m_filament_colours.size();

            // In cycle mode, tokens "1"/"2" map directly to physical filaments 1/2,
            // and tokens "3".."9" map directly to physical filaments 3..9.
            std::vector<unsigned int> sequence;
            MixedFilament dummy_mf;
            dummy_mf.component_a = 1;
            dummy_mf.component_b = 2;
            const std::vector<std::string> group_strs = MixedFilamentManager::split_pattern_groups(normalized);
            for (const std::string &group : group_strs) {
                const std::vector<std::string> tokens =
                    MixedFilamentManager::split_pattern_group_to_tokens(group, num_physical);
                for (const std::string &token : tokens) {
                    const unsigned int extruder_id =
                        MixedFilamentManager::physical_filament_from_token(token, dummy_mf, num_physical);
                    if (extruder_id >= 1 && extruder_id <= num_physical)
                        sequence.push_back(extruder_id);
                }
            }

            if (!sequence.empty()) {
                std::vector<wxColour> palette;
                palette.reserve(m_filament_colours.size());
                for (const auto& s : m_filament_colours)
                    palette.push_back(parse_mixed_color(s));
                wxColour result = blend_sequence_filament_mixer(palette, sequence);
                return wxString::Format("#%02X%02X%02X", result.Red(), result.Green(), result.Blue()).ToStdString();
            }
        }
    }

    if (n == 2) {
        int ia = safe_idx(get_filament_index(0));
        int ib = safe_idx(get_filament_index(1));
        int w = (m_current_mode == MODE_RATIO) ? val : 50;
        return MixedFilamentManager::blend_color(
            m_filament_colours[ia], m_filament_colours[ib], 100 - w, w);
    }

    // 3-filament ratio mode: linear weighted average matching tri picker rendering
    if (n == 3 && m_current_mode == MODE_RATIO) {
        auto get_col = [&](int row) {
            return parse_mixed_color(m_filament_colours[safe_idx(get_filament_index(row))]);
        };
        wxColour c0 = get_col(0), c1 = get_col(1), c2 = get_col(2);
        int r = (int)(c0.Red()   * m_tri_wx + c1.Red()   * m_tri_wy + c2.Red()   * m_tri_wz + 0.5);
        int g = (int)(c0.Green() * m_tri_wx + c1.Green() * m_tri_wy + c2.Green() * m_tri_wz + 0.5);
        int b = (int)(c0.Blue()  * m_tri_wx + c1.Blue()  * m_tri_wy + c2.Blue()  * m_tri_wz + 0.5);
        return wxString::Format("#%02X%02X%02X",
            std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(b, 0, 255)).ToStdString();
    }

    int per = 100 / n;
    int rem = 100 - per * n;
    std::vector<std::pair<std::string, int>> cp;
    for (int i = 0; i < n; ++i) {
        int idx = safe_idx(get_filament_index(i));
        cp.push_back(std::make_pair(m_filament_colours[idx], per + (i == 0 ? rem : 0)));
    }
    return MixedFilamentManager::blend_color_multi(cp);
}

void MixedFilamentDialog::draw_strip(wxDC& dc, wxPanel* panel)
{
    const wxSize sz = panel->GetClientSize();
    dc.SetBackground(wxBrush(panel->GetBackgroundColour()));
    dc.Clear();
    if (sz.x <= 0 || sz.y <= 0 || m_filament_colours.empty() || m_filament_rows.empty())
        return;
    int n = (int)m_filament_rows.size();
    static constexpr int STRIP_SEGMENTS = 20;
    bool vertical = (m_current_mode == MODE_RATIO && (n == 2 || n == 3)) || m_current_mode == MODE_CYCLE;
    int total_px = vertical ? sz.y : sz.x;

    // In 2-color ratio mode, build a pattern reflecting the A:B ratio
    std::vector<int> pattern;
    if (m_current_mode == MODE_RATIO && n == 2 && m_gradient_selector) {
        int val = m_gradient_selector->value();
        const int pct_b = std::clamp(val, 0, 100);
        const int pct_a = 100 - pct_b;
        int ratio_a = 1, ratio_b = 0;
        if (pct_b >= 100) {
            ratio_a = 0; ratio_b = 1;
        } else if (pct_b > 0) {
            const bool b_major = pct_b >= pct_a;
            const int major = b_major ? pct_b : pct_a;
            const int minor = b_major ? pct_a : pct_b;
            const int g = std::gcd(major, minor);
            ratio_a = b_major ? (minor / g) : (major / g);
            ratio_b = b_major ? (major / g) : (minor / g);
            // Cap total stripes to 20 for visual clarity in preview
            if (ratio_a + ratio_b > 20) {
                const double scale = 20.0 / (ratio_a + ratio_b);
                ratio_a = std::max(1, (int)std::round(ratio_a * scale));
                ratio_b = std::max(1, (int)std::round(ratio_b * scale));
            }
        }
        const int cycle = std::max(1, ratio_a + ratio_b);
        for (int pos = 0; pos < cycle; ++pos) {
            const int b_before = (pos * ratio_b) / cycle;
            const int b_after  = ((pos + 1) * ratio_b) / cycle;
            pattern.push_back((b_after > b_before) ? 1 : 0);
        }
    } else if (m_current_mode == MODE_RATIO && n == 3) {
        int w0 = std::max(1, (int)std::round(m_tri_wx * 100));
        int w1 = std::max(1, (int)std::round(m_tri_wy * 100));
        int w2 = std::max(1, 100 - w0 - w1);
        int g = std::gcd(std::gcd(w0, w1), w2);
        if (g > 1) { w0 /= g; w1 /= g; w2 /= g; }
        const int counts[3] = {w0, w1, w2};
        const int total = w0 + w1 + w2;
        int emitted[3] = {0, 0, 0};
        for (int pos = 0; pos < total; ++pos) {
            int best = 0;
            double best_score = -1e9;
            for (int i = 0; i < 3; ++i) {
                double score = double(pos + 1) * double(counts[i]) / double(total) - double(emitted[i]);
                if (score > best_score) { best_score = score; best = i; }
            }
            ++emitted[best];
            pattern.push_back(best);
        }
    } else if (m_current_mode == MODE_CYCLE && m_pattern_ctrl) {
        // Decode pattern using the same logic as MixedFilamentManager
        const std::string raw = into_u8(m_pattern_ctrl->GetValue());
        const std::string normalized = MixedFilamentManager::normalize_manual_pattern(raw);
        const size_t num_physical = m_filament_colours.size();

        // In cycle mode, tokens "1"/"2" map directly to physical filaments 1/2.
        MixedFilament dummy_mf;
        dummy_mf.component_a = 1;
        dummy_mf.component_b = 2;
        const std::vector<std::string> group_strs = MixedFilamentManager::split_pattern_groups(normalized);
        for (const std::string &group : group_strs) {
            const std::vector<std::string> tokens =
                MixedFilamentManager::split_pattern_group_to_tokens(group, num_physical);
            for (const std::string &token : tokens) {
                const unsigned int extruder_id =
                    MixedFilamentManager::physical_filament_from_token(token, dummy_mf, num_physical);
                if (extruder_id >= 1 && extruder_id <= num_physical)
                    pattern.push_back(-(int)extruder_id);
            }
        }
        if (pattern.empty())
            for (int i = 0; i < n; ++i) pattern.push_back(i);
    } else {
        for (int i = 0; i < n; ++i) pattern.push_back(i);
    }

    if (pattern.empty())
        return;

    for (int s = 0; s < STRIP_SEGMENTS; ++s) {
        int entry = pattern[s % (int)pattern.size()];
        int idx;
        if (entry < 0) {
            idx = std::max(0, std::min(-entry - 1, (int)m_filament_colours.size() - 1));
        } else {
            int row = std::min(entry, n - 1);
            idx = get_filament_index(row);
            idx = std::max(0, std::min(idx, (int)m_filament_colours.size() - 1));
        }
        dc.SetBrush(wxBrush(parse_mixed_color(m_filament_colours[idx])));
        dc.SetPen(*wxTRANSPARENT_PEN);
        if (vertical) {
            int y0 = s * total_px / STRIP_SEGMENTS;
            int y1 = (s + 1) * total_px / STRIP_SEGMENTS;
            dc.DrawRectangle(0, total_px - y1, sz.x, y1 - y0);
        }
        else {
            int x0 = s * total_px / STRIP_SEGMENTS;
            int x1 = (s + 1) * total_px / STRIP_SEGMENTS;
            dc.DrawRectangle(x0, 0, x1 - x0, sz.y);
        }
    }

    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour(180, 180, 180)), 1));
    dc.DrawRectangle(0, 0, sz.x, sz.y);
}

void MixedFilamentDialog::build_swatch_grid()
{
    int n = (int)m_filament_colours.size();
    if (n < 2) return;

    const auto display_context = build_mixed_filament_display_context(m_filament_colours);

    // Keep the existing limit for triple mixes; pairs use every physical filament.
    constexpr int kMaxSwatchFilaments = 6;
    struct Candidate {
        wxColour color;
        wxString tooltip;
        // For pair: row indices and b_pct. For triple: row indices and weights.
        int rows[3] = {0, 0, 0};
        int n_rows   = 2;
        int b_pct    = 50;       // used when n_rows == 2
        double wx    = 1.0/3.0;  // used when n_rows == 3
        double wy    = 1.0/3.0;
        double wz    = 1.0/3.0;
    };

    std::vector<Candidate> candidates;

    if (m_current_mode == MODE_RATIO) {
        auto add_mix = [&](int i, int j, int k, const std::vector<int>& weights) {
            Candidate c;
            c.rows[0] = i;
            c.rows[1] = j;
            c.rows[2] = k;
            c.n_rows  = int(weights.size());
            c.b_pct   = weights[1];
            c.wx      = weights[0] / 100.0;
            c.wy      = weights[1] / 100.0;
            c.wz      = weights.size() == 3 ? weights[2] / 100.0 : 0.0;
            std::vector<unsigned int> ids;
            for (int r = 0; r < c.n_rows; ++r) {
                ids.push_back(unsigned(c.rows[r] + 1));
                if (r != 0)
                    c.tooltip += " + ";
                c.tooltip += wxString::Format("F%d(%d%%)", c.rows[r] + 1, weights[r]);
            }
            c.color = parse_mixed_color(blend_mixed_components(ids, weights, display_context));
            candidates.push_back(c);
        };
        for (int i = 0; i < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                add_mix(i, j, 0, {50, 50});
                add_mix(i, j, 0, {66, 34});
            }
        }
        const int triple_count = std::min(n, kMaxSwatchFilaments);
        for (int i = 0; i < triple_count; ++i) {
            for (int j = i + 1; j < triple_count; ++j) {
                for (int k = j + 1; k < triple_count; ++k) {
                    add_mix(i, j, k, {33, 33, 34});
                    for (int dominant = 0; dominant < 3; ++dominant) {
                        std::vector<int> weights = {25, 25, 25};
                        weights[dominant]        = 50;
                        add_mix(i, j, k, weights);
                    }
                }
            }
        }
    } else if (m_current_mode == MODE_MATCH) {
        const auto presets = build_color_match_presets(m_filament_colours, m_match_min_pct);
        const auto target = m_match_target_picker->GetBackgroundColour();
        for (const auto& preset : presets) {
            if (!preset.valid) continue;
            Candidate c;
            c.color   = preset.preview_color;
            c.tooltip = from_u8(summarize_color_match_recipe(preset));
            auto decoded = MixedFilamentManager::decode_gradient_component_ids(preset.gradient_component_ids);
            if (decoded.size() >= 2) {
                c.rows[0] = (int)decoded[0] - 1; c.rows[1] = (int)decoded[1] - 1;
                c.n_rows = 2; c.b_pct = preset.mix_b_percent;
                if (decoded.size() >= 3) {
                    c.rows[2] = (int)decoded[2] - 1; c.n_rows = 3;
                    auto w = decode_color_match_gradient_weights(preset.gradient_component_weights, 3);
                    if (w.size() >= 3) { c.wx = w[0]/100.0; c.wy = w[1]/100.0; c.wz = w[2]/100.0; }
                }
            } else {
                c.rows[0] = (int)preset.component_a - 1; c.rows[1] = (int)preset.component_b - 1;
                c.n_rows = 2; c.b_pct = preset.mix_b_percent;
            }
            if (m_match_target_changed &&
                std::any_of(c.rows, c.rows + c.n_rows,
                            [&](int idx) { return parse_mixed_color(m_filament_colours[idx]) == target; }))
                continue;
            candidates.push_back(c);
        }
    } else if (m_current_mode == MODE_GRADIENT) {
        auto add_gradient = [&](int i, int j, int k = -1) {
            Candidate c;
            c.rows[0] = i;
            c.rows[1] = j;
            c.n_rows  = k < 0 ? 2 : 3;
            c.tooltip = wxString::Format(_L("F%d → F%d"), i + 1, j + 1);
            if (k >= 0) {
                c.rows[2] = k;
                c.tooltip = wxString::Format(_L("F%d → F%d → F%d"), i + 1, j + 1, k + 1);
            }
            candidates.push_back(c);
        };
        for (int i = 0; i < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                add_gradient(i, j);
                add_gradient(j, i);
            }
        }
        // Offer every ordering of three distinct filaments. A middle color
        // need not lie between the endpoints in RGB space (e.g. CMYW palettes).
        for (int i = 0; i < n; ++i) {
            for (int k = i + 1; k < n; ++k) {
                for (int j = 0; j < n; ++j) {
                    if (j == i || j == k)
                        continue;
                    add_gradient(i, j, k);
                    add_gradient(k, j, i);
                }
            }
        }
    } else {
        for (int i = 0; i < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                std::string blended = MixedFilamentManager::blend_color(
                    m_filament_colours[i], m_filament_colours[j], 50, 50);
                Candidate c;
                c.color   = parse_mixed_color(blended);
                c.tooltip = wxString::Format("F%d + F%d", i + 1, j + 1);
                c.rows[0] = i;
                c.rows[1] = j;
                c.n_rows  = 2;
                c.b_pct   = 50;
                candidates.push_back(c);
            }
        }
    }

    m_swatch_min_weights.clear();
    std::vector<MixedSwatchGrid::Group> groups;
    int                                 group_count = 0;
    const bool                          grouped     = m_current_mode == MODE_RATIO || m_current_mode == MODE_GRADIENT;
    if (!grouped)
        groups.emplace_back();

    for (const auto& cand : candidates) {
        {
            std::vector<unsigned int> fids;
            for (int r = 0; r < cand.n_rows; ++r)
                fids.push_back(static_cast<unsigned int>(cand.rows[r]));
            if (!is_filament_compatible(fids))
                continue;
        }

        if (grouped && group_count != cand.n_rows) {
            group_count = cand.n_rows;
            groups.emplace_back();
            groups.back().title = m_current_mode == MODE_GRADIENT ?
                                      (group_count == 2 ? _L("2-Material Gradients") : _L("3-Material Gradients")) :
                                      (group_count == 2 ? _L("2-Material Mixes") : _L("3-Material Mixes"));
        }

        MixedFilament mf;
        mf.component_a      = unsigned(cand.rows[0] + 1);
        mf.component_b      = unsigned(cand.rows[1] + 1);
        mf.custom = true;
        mf.gradient_enabled = m_current_mode == MODE_GRADIENT;
        if (mf.gradient_enabled) {
            mf.gradient_start = 1.f;
            mf.gradient_end   = 0.f;
            mf.gradient_solid_widths.assign(cand.n_rows, 0.03f);
            std::vector<unsigned int> ids;
            for (int r = 0; r < cand.n_rows; ++r)
                ids.push_back(unsigned(cand.rows[r] + 1));
            mf.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(ids);
        } else {
            mf.display_color = wxString::Format("#%02X%02X%02X", cand.color.Red(), cand.color.Green(), cand.color.Blue()).ToStdString();
        }

        MixedSwatchGrid::Swatch swatch;
        swatch.mf      = mf;
        swatch.tooltip = cand.tooltip;

        swatch.activate = [this, cand]() {
            if (m_current_mode == MODE_MATCH) {
                // Directly update tri picker with preset config (no target update, no recipe search)
                if (cand.n_rows >= 3) {
                    m_match_tri_indices = {cand.rows[0], cand.rows[1], cand.rows[2]};
                    m_match_tri_wx = cand.wx; m_match_tri_wy = cand.wy; m_match_tri_wz = cand.wz;
                    m_match_tri_weights = {cand.wx, cand.wy, cand.wz};
                } else if (cand.n_rows == 2) {
                    m_match_tri_indices = {cand.rows[0], cand.rows[1]};
                    m_match_tri_weights = {(double)(100 - cand.b_pct) / 100.0, (double)cand.b_pct / 100.0};
                    m_match_tri_wx = m_match_tri_weights[0]; m_match_tri_wy = m_match_tri_weights[1];
                    if (m_match_gradient_selector) {
                        m_match_gradient_selector->set_value(cand.b_pct);
                        int ia = std::clamp(cand.rows[0], 0, (int)m_filament_colours.size() - 1);
                        int ib = std::clamp(cand.rows[1], 0, (int)m_filament_colours.size() - 1);
                        m_match_gradient_selector->set_colors(
                            parse_mixed_color(m_filament_colours[ia]),
                            parse_mixed_color(m_filament_colours[ib]));
                    }
                }
                if (m_match_gradient_selector && cand.n_rows >= 3 && m_match_tri_indices.size() >= 2) {
                    int ia = std::clamp(m_match_tri_indices[0], 0, (int)m_filament_colours.size() - 1);
                    int ib = std::clamp(m_match_tri_indices[1], 0, (int)m_filament_colours.size() - 1);
                    m_match_gradient_selector->set_colors(
                        parse_mixed_color(m_filament_colours[ia]),
                        parse_mixed_color(m_filament_colours[ib]));
                }
                rebuild_match_legend();
                update_ratio_or_tri_visibility();  // switch gradient/tri based on actual filament count
                if (m_match_tri_picker)  m_match_tri_picker->Refresh();
                if (m_match_blend_panel) m_match_blend_panel->Refresh();
                mark_match_adjusted();
                update_compatibility_warning();
                return;
            }
            // Applying a preset can change the number of rows and rebuild the
            // swatch grid. Defer that work until this badge's event has returned.
            wxWeakRef<wxWindow> weak_self(this);
            CallAfter([weak_self, cand, mode = m_current_mode]() {
                if (!weak_self)
                    return;
                auto* self = static_cast<MixedFilamentDialog*>(weak_self.get());
                if (self->m_current_mode != mode)
                    return;
                self->m_result.component_a = unsigned(cand.rows[0] + 1);
                self->m_result.component_b = unsigned(cand.rows[1] + 1);
                std::vector<unsigned int> extra_ids;
                if (cand.n_rows == 3)
                    extra_ids.push_back(unsigned(cand.rows[2] + 1));
                self->m_result.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(extra_ids);
                if (self->m_current_mode == MODE_GRADIENT) {
                    self->m_gradient_direction = 0;
                    self->m_result.gradient_stop_positions.clear();
                    self->m_result.gradient_solid_widths.assign(cand.n_rows, 0.03f);
                } else if (cand.n_rows == 2) {
                    self->m_gradient_selector->set_value(cand.b_pct);
                } else {
                    self->m_tri_wx = cand.wx;
                    self->m_tri_wy = cand.wy;
                    self->m_tri_wz = cand.wz;
                }
                self->rebuild_filament_rows();
                self->update_compatibility_warning();
                self->m_swatch_card->Layout();
                self->m_scrolled_content->Layout();
                self->m_scrolled_content->FitInside();
                self->Layout();
            });
        };

        // Single-filament badges are always visible regardless of the min-mix slider.
        int min_w = 100;
        if (cand.n_rows == 2)
            min_w = std::min(100 - cand.b_pct, cand.b_pct);
        else if (cand.n_rows == 3)
            min_w = static_cast<int>(std::min({cand.wx, cand.wy, cand.wz}) * 100.0 + 0.5);
        // n_rows == 1 or unknown: badge is always visible (sentinel 100).
        m_swatch_min_weights.push_back(min_w);
        swatch.min_weight = min_w;

        groups.back().swatches.push_back(std::move(swatch));
    }

    m_swatch_grid_panel->set_groups(std::move(groups), display_context, m_current_mode == MODE_GRADIENT);
}

/**
 * Apply the match-mode minimum ratio to the swatch grid: swatches whose smallest
 * component weight falls below m_match_min_pct are hidden and the rest close up.
 */
void MixedFilamentDialog::rebuild_swatch_sizer()
{
    if (m_current_mode != MODE_MATCH) return;
    m_swatch_grid_panel->set_min_weight(m_match_min_pct);
    m_swatch_card->Layout();
    m_swatch_card->Refresh();
    layout_content();
}

std::vector<unsigned int> MixedFilamentDialog::original_filaments(size_t limit) const
{
    if (!m_edit_seed)
        return {};

    const auto decoded = MixedFilamentManager::decode_gradient_component_ids(m_edit_seed->gradient_component_ids);
    std::vector<unsigned int> ids;
    auto append = [&](unsigned int id) {
        if (ids.size() < limit && id > 0 && id <= m_filament_colours.size() &&
            std::find(ids.begin(), ids.end(), id) == ids.end())
            ids.push_back(id);
    };
    if (decoded.empty() || decoded.front() != m_edit_seed->component_a) {
        append(m_edit_seed->component_a);
        append(m_edit_seed->component_b);
    }
    for (unsigned int id : decoded)
        append(id);
    return ids;
}

MixedFilament MixedFilamentDialog::seed_row_mode(int mode_index) const
{
    if (m_edit_seed && mode_index == m_edit_source_mode)
        return *m_edit_seed;

    MixedFilament seed;
    const bool sync_filaments =
        (mode_index == MODE_RATIO && m_edit_source_mode == MODE_GRADIENT) ||
        (mode_index == MODE_GRADIENT && (m_edit_source_mode == MODE_RATIO || m_edit_source_mode == MODE_MATCH));
    if (sync_filaments) {
        const auto ids = original_filaments(max_filaments_for_mode(mode_index));
        if (ids.size() >= 2) {
            seed.component_a = ids[0];
            seed.component_b = ids[1];
            seed.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(ids);
        }
    }
    return seed;
}

void MixedFilamentDialog::on_mode_changed(int mode_index)
{
    if (!m_filament_rows.empty()) {
        if (m_current_mode == MODE_RATIO) {
            sync_rows_to_result();
            m_result.mix_b_percent = m_gradient_selector->value();
            m_ratio_draft = m_result;
        } else if (m_current_mode == MODE_GRADIENT) {
            sync_rows_to_result();
            m_gradient_draft = m_result;
        }
    }
    m_current_mode = mode_index;
    if (mode_index == MODE_RATIO) {
        m_result = m_ratio_draft.value_or(seed_row_mode(mode_index));
        m_gradient_selector->restore_value(m_result.mix_b_percent);
    } else if (mode_index == MODE_GRADIENT) {
        m_result = m_gradient_draft.value_or(seed_row_mode(mode_index));
        if (!m_gradient_draft && m_edit_source_mode != MODE_GRADIENT)
            m_gradient_direction = 0;
    } else {
        m_result = seed_row_mode(mode_index);
    }

    if (mode_index == MODE_MATCH && !m_match_state_persisted) {
        const size_t num_physical = m_filament_colours.size();
        const bool restore_ratio = m_edit_seed && m_edit_source_mode == MODE_MATCH;
        auto ids = restore_ratio || m_edit_source_mode == MODE_GRADIENT ? original_filaments(3) : std::vector<unsigned int>{};
        if (ids.size() < 2) {
            ids.clear();
            for (unsigned int id = 1; id <= std::min<size_t>(num_physical, 3); ++id)
                ids.push_back(id);
        }

        m_match_tri_indices.clear();
        for (unsigned int id : ids)
            m_match_tri_indices.push_back(static_cast<int>(id) - 1);

        std::vector<int> weights = ids.size() >= 3 ? std::vector<int>{50, 25, 25} : std::vector<int>{50, 50};
        if (restore_ratio) {
            if (ids.size() >= 3) {
                auto saved = decode_color_match_gradient_weights(m_edit_seed->gradient_component_weights, 3);
                if (!saved.empty())
                    weights = std::move(saved);
            } else if (ids.size() == 2) {
                const int b = std::clamp(m_edit_seed->mix_b_percent, 0, 100);
                weights = {100 - b, b};
            }
        }

        const double total = std::accumulate(weights.begin(), weights.end(), 0.0);
        m_match_tri_weights.clear();
        for (int weight : weights)
            m_match_tri_weights.push_back(total > 0 ? double(weight) / total : 1.0 / weights.size());
        m_match_tri_wx = m_match_tri_weights[0];
        m_match_tri_wy = m_match_tri_weights[1];
        m_match_tri_wz = m_match_tri_weights.size() >= 3 ? m_match_tri_weights[2] : 0.0;

        if (m_match_tri_indices.size() >= 2) {
            m_match_gradient_selector->set_colors(
                parse_mixed_color(m_filament_colours[m_match_tri_indices[0]]),
                parse_mixed_color(m_filament_colours[m_match_tri_indices[1]]));
            if (m_match_tri_indices.size() == 2) {
                const int b_pct = int(std::lround(m_match_tri_wy * 100));
                // Restore legacy recipes even if they predate the new minimum.
                // Dragging the slider will apply the current range.
                m_match_gradient_selector->restore_value(b_pct);
            }
        }

        wxColour default_target("#26A69A");
        std::vector<wxColour> palette;
        palette.reserve(num_physical);
        for (const auto& hex : m_filament_colours)
            palette.push_back(parse_mixed_color(hex));
        if (num_physical >= 3) {
            const auto recipe = build_multi_color_match_candidate(palette, {1u, 2u, 3u}, {50, 25, 25}, m_match_min_pct);
            if (recipe.valid) default_target = recipe.preview_color;
        } else if (num_physical == 2) {
            const auto recipe = build_pair_color_match_candidate(palette, 1u, 2u, 50, m_match_min_pct);
            if (recipe.valid) default_target = recipe.preview_color;
        }
        m_match_target_picker->SetBackgroundColour(default_target);
        m_match_hex_input->ChangeValue(default_target.GetAsString(wxC2S_HTML_SYNTAX).Mid(1));
        m_match_state_persisted = true;
        rebuild_match_legend();
    }

    rebuild_filament_rows();
    update_ratio_or_tri_visibility();
    update_preview();
    m_error_panel->Hide();
    m_warning_panel->Hide();
    if (mode_index == MODE_CYCLE)
        validate_cycle_pattern();
    else
        update_compatibility_warning();
    layout_content();
    if (m_scrolled_content)
        m_scrolled_content->Scroll(0, 0);
}

void MixedFilamentDialog::update_gradient_selector_colors()
{
    if (!m_gradient_selector || m_filament_rows.size() < 2) return;
    int ia = get_filament_index(0);
    int ib = get_filament_index(1);
    ia = std::max(0, std::min(ia, (int)m_filament_colours.size()-1));
    ib = std::max(0, std::min(ib, (int)m_filament_colours.size()-1));
    wxColour ca = parse_mixed_color(m_filament_colours[ia]);
    wxColour cb = parse_mixed_color(m_filament_colours[ib]);
    m_gradient_selector->set_colors(ca, cb);

    update_legend_text();
}

void MixedFilamentDialog::rebuild_cycle_legend()
{
    if (!m_cycle_legend_sizer || !m_pattern_ctrl) return;

    m_cycle_legend_sizer->Clear(true);
    m_cycle_legend_labels.clear();

    const std::string raw = into_u8(m_pattern_ctrl->GetValue());
    const std::string normalized = MixedFilamentManager::normalize_manual_pattern(raw);

    if (!normalized.empty()) {
        const int num_physical = (int)m_filament_colours.size();
        if (num_physical >= 2) {
            // Decode pattern to filament IDs (same logic as draw_strip / collect_result)
            MixedFilament dummy_mf;
            dummy_mf.component_a = 1;
            dummy_mf.component_b = 2;
            std::vector<unsigned int> sequence;
            const std::vector<std::string> group_strs = MixedFilamentManager::split_pattern_groups(normalized);
            for (const std::string& group : group_strs) {
                const auto tokens = MixedFilamentManager::split_pattern_group_to_tokens(group, num_physical);
                for (const auto& token : tokens) {
                    unsigned int eid = MixedFilamentManager::physical_filament_from_token(token, dummy_mf, num_physical);
                    if (eid >= 1 && eid <= (unsigned)num_physical) sequence.push_back(eid);
                }
            }

            if (!sequence.empty()) {
                // Count occurrences
                std::map<unsigned int, int> counts;
                for (unsigned int eid : sequence) counts[eid]++;

                const int total = (int)sequence.size();

                // Compute floor percentages first, then distribute remainder via largest remainders
                // to guarantee sum=100. This matches summarize_cycle_pattern_text in Plater.
                std::vector<std::pair<unsigned int, int>> sorted_cnts(counts.begin(), counts.end());
                std::sort(sorted_cnts.begin(), sorted_cnts.end(),
                          [](const auto& a, const auto& b) { return a.first < b.first; });

                std::vector<int> pcts(sorted_cnts.size());
                int sum_pct = 0;
                for (size_t i = 0; i < sorted_cnts.size(); ++i) {
                    pcts[i] = int((static_cast<long long>(sorted_cnts[i].second) * 100) / total);
                    sum_pct += pcts[i];
                }

                if (sum_pct < 100) {
                    std::vector<std::pair<size_t, int>> rem;
                    rem.reserve(sorted_cnts.size());
                    for (size_t i = 0; i < sorted_cnts.size(); ++i)
                        rem.emplace_back(i, int((static_cast<long long>(sorted_cnts[i].second) * 100) % total));
                    std::sort(rem.begin(), rem.end(), [](const auto& a, const auto& b) {
                        if (a.second != b.second) return a.second > b.second;
                        return a.first < b.first;
                    });
                    for (int extra = 100 - sum_pct; extra > 0; --extra) {
                        pcts[rem.front().first]++;
                        rem.erase(rem.begin());
                    }
                }

                for (size_t i = 0; i < sorted_cnts.size(); ++i) {
                    unsigned int eid = sorted_cnts[i].first;
                    int pct         = pcts[i];
                    int idx = (int)eid - 1;
                    if (idx < 0 || idx >= num_physical) continue;

                        // Badge + label pair
                        auto* pair = new wxBoxSizer(wxHORIZONTAL);

                        MixedFilamentDisplayContext ctx;
                        ctx.num_physical = m_filament_colours.size();
                        ctx.physical_colors = m_filament_colours;
                        MixedFilament mf;
                        mf.display_color = m_filament_colours[idx];
                        mf.custom = true;
                        auto* badge = new MixedFilamentBadge(m_cycle_legend_panel, wxID_ANY, eid, mf, ctx, true, 12);
                        pair->Add(badge, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));

                        auto* lbl = new wxStaticText(m_cycle_legend_panel, wxID_ANY, wxString::Format("%d%%", pct));
                        lbl->SetFont(Label::Body_12);
                        lbl->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#242424")));
                        lbl->SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
                        pair->Add(lbl, 0, wxALIGN_CENTER_VERTICAL);
                        m_cycle_legend_labels.push_back(lbl);

                        m_cycle_legend_sizer->Add(pair, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));
                }
            }
        }
    }

    m_cycle_legend_panel->Layout();
    if (m_cycle_card) {
        m_cycle_card->Layout();
        m_cycle_card->Refresh();
    }
    if (m_scrolled_content) {
        m_scrolled_content->Layout();
        m_scrolled_content->FitInside();
        m_scrolled_content->Refresh();
    }
}

void MixedFilamentDialog::validate_cycle_pattern(bool finalize)
{
    if (!m_pattern_ctrl) return;

    const std::string raw = into_u8(m_pattern_ctrl->GetValue());
    if (raw.empty() && !finalize) {
        set_error(_L("Enter a filament cycle pattern."));
        return;
    }

    bool has_invalid_chars = false;
    std::string filtered;
    filtered.reserve(raw.size());
    for (char c : raw) {
        if (c == ',' || c == '[' || c == ']' ||
            (c >= '0' && c <= '9')) {
            filtered.push_back(c);
        } else {
            has_invalid_chars = true;
        }
    }

    const bool has_leading_trailing_comma = !raw.empty() && (raw.front() == ',' || raw.back() == ',');

    const std::string normalized = MixedFilamentManager::normalize_manual_pattern(filtered);
    const bool is_malformed = !filtered.empty() && normalized.empty();

    if (has_leading_trailing_comma) {
        set_error(_L("Leading or trailing commas are not allowed."));
        return;
    }

    if (has_invalid_chars) {
        set_error(_L("Invalid characters found. Only digits, square brackets ([ and ]), and commas (,) are allowed."));
        return;
    }

    if (is_malformed) {
        set_error(_L("Unrecognized pattern format. Please check the pattern syntax."));
        return;
    }

    // Validate that all directly-referenced physical filament IDs exist.
    // H4: only validate when there are at least 2 physical filaments and a non-empty pattern.
    const int num_physical = (int)m_filament_colours.size();
    if (num_physical >= 2 && !normalized.empty()) {
        auto parsed = parse_cycle_pattern(normalized, num_physical);
        if (parsed.invalid_id != 0) {
            set_error(
                wxString::Format(_L("Filament %d not recognized. Please re-enter."), (int)parsed.invalid_id));
            return;
        }
        if (!parsed.invalid_token.empty()) {
            set_error(_L("Unrecognized pattern format. Please check the pattern syntax."));
            return;
        }
    }

    update_compatibility_warning();

    const std::string final_text = normalized.empty() ? "12" : normalized;

    if (m_cycle_card) m_cycle_card->Freeze();

    if (finalize && final_text != raw) {
        m_pattern_ctrl->ChangeValue(from_u8(final_text));
    }

    if (m_cycle_preview_surface) m_cycle_preview_surface->Refresh();
    rebuild_cycle_legend();

    if (m_cycle_card) {
        m_cycle_card->Thaw();
        m_cycle_card->Refresh();
    }
}

MixedFilament MixedFilamentDialog::gradient_editor_entry() const
{
    MixedFilament             entry = m_result;
    std::vector<unsigned int> ids;
    for (size_t i = 0; i < m_filament_rows.size(); ++i)
        ids.push_back(unsigned(std::max(0, get_filament_index(int(i))) + 1));
    entry.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(ids);
    if (ids.size() >= 2) {
        entry.component_a = ids[0];
        entry.component_b = ids[1];
    }
    // New recipes use 3%; old gradients inherit their saved process width until
    // edited, then store their effective per-color widths with the recipe.
    if (entry.gradient_solid_widths.empty()) {
        const auto context = build_mixed_filament_display_context(m_filament_colours);
        const float fallback = m_result.gradient_enabled ? float(context.preview_settings.gradient_middle_window) : 0.03f;
        entry.gradient_solid_widths.assign(ids.size(), fallback);
    } else {
        if (entry.gradient_solid_widths.size() < ids.size())
            entry.gradient_solid_widths.back() = 0.03f;
        entry.gradient_solid_widths.resize(ids.size(), 0.03f);
    }
    if (!entry.gradient_solid_widths.empty()) {
        entry.gradient_solid_widths.front() = 0.f;
        entry.gradient_solid_widths.back() = 0.f;
    }
    entry.gradient_enabled = true;
    entry.gradient_start   = m_gradient_direction == 0 ? 1.f : 0.f;
    entry.gradient_end     = 1.f - entry.gradient_start;
    return entry;
}

void MixedFilamentDialog::update_preview()
{
    if (m_gradient_stops)
        m_gradient_stops->refresh_recipe();
    if ((int)m_filament_rows.size() == 2)
        update_gradient_selector_colors();
    update_legend_text();
    if (m_preview_panel)       m_preview_panel->Refresh();
    if (m_ratio_preview_surface) m_ratio_preview_surface->Refresh();
    if (m_tri_picker)          m_tri_picker->Refresh();
    if (m_cycle_preview_surface) m_cycle_preview_surface->Refresh();
    // Match mode widgets
    if (m_match_tri_picker)    m_match_tri_picker->Refresh();
    if (m_match_blend_panel)   m_match_blend_panel->Refresh();
}

void MixedFilamentDialog::collect_result()
{
    sync_rows_to_result();
    m_result.ui_mode = m_current_mode;
    int val = m_gradient_selector ? m_gradient_selector->value() : 50;
    m_result.mix_b_percent = val;
    if (m_current_mode == MODE_GRADIENT)
        m_result.gradient_solid_widths = gradient_editor_entry().gradient_solid_widths;
    else {
        m_result.gradient_stop_positions.clear();
        m_result.gradient_solid_widths.clear();
        m_result.gradient_min_stop_gap = MixedFilament::k_default_gradient_min_stop_gap;
    }
    // Default: drop Z-gradient state. Only MODE_GRADIENT re-enables it below.
    m_result.gradient_enabled = false;
    switch (m_current_mode) {
    case MODE_RATIO:
        m_result.gradient_component_weights.clear();
        if ((int)m_filament_rows.size() == 3) {
            m_result.distribution_mode = int(MixedFilament::LayerCycle);
            m_result.manual_pattern.clear();
            // Store all 3 filament ids (1-based) so gradient_component_ids has 3 entries,
            // which lets resolve() enter the weighted gradient branch.
            {
                std::vector<unsigned int> all_ids;
                for (int i = 0; i < 3; ++i) {
                    int s = get_filament_index(i);
                    if (s >= 0)
                        all_ids.push_back((unsigned int)(s + 1));
                }
                m_result.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(all_ids);
            }
            int r0 = (int)(m_tri_wx * 100 + 0.5);
            int r1 = (int)(m_tri_wy * 100 + 0.5);
            int r2 = 100 - r0 - r1;
            m_result.gradient_component_weights =
                std::to_string(r0) + "/" + std::to_string(r1) + "/" + std::to_string(r2);
        } else {
            m_result.distribution_mode = int(MixedFilament::Simple);
            m_result.gradient_component_ids.clear();
            m_result.manual_pattern.clear();
            const int pct_b = std::clamp(val, 0, 100);
            int ratio_a = 1, ratio_b = 0;
            if (pct_b >= 100) {
                ratio_a = 0; ratio_b = 1;
            } else if (pct_b > 0) {
                const int pct_a      = 100 - pct_b;
                const bool b_is_major = pct_b >= pct_a;
                const int major_pct   = b_is_major ? pct_b : pct_a;
                const int minor_pct   = b_is_major ? pct_a : pct_b;
                const int g = std::gcd(major_pct, minor_pct);
                ratio_a = b_is_major ? (minor_pct / g) : (major_pct / g);
                ratio_b = b_is_major ? (major_pct / g) : (minor_pct / g);
            }
            m_result.ratio_a = std::max(0, ratio_a);
            m_result.ratio_b = std::max(0, ratio_b);
        }
        break;
    case MODE_CYCLE: {
        const std::string raw = m_pattern_ctrl ? into_u8(m_pattern_ctrl->GetValue()) : std::string();
        const std::string norm = MixedFilamentManager::normalize_manual_pattern(raw);
        m_result.distribution_mode = int(MixedFilament::Simple);
        m_result.manual_pattern = norm.empty() ? "12" : norm;
        m_result.gradient_component_ids.clear();
        m_result.gradient_component_weights.clear();
        // In cycle mode, tokens "1"/"2" map directly to physical filaments 1/2.
        m_result.component_a = 1;
        m_result.component_b = 2;
        break;
    }
    case MODE_MATCH: {
        // Always save current tri/gradient state — reflects what user actually set
        m_result.distribution_mode = int(MixedFilament::Simple);
        m_result.manual_pattern.clear();
        m_result.ratio_a = 1;
        m_result.ratio_b = 1;
        if (!m_match_tri_indices.empty()) {
            m_result.component_a = (unsigned)(m_match_tri_indices[0] + 1);
            m_result.component_b = (unsigned)(m_match_tri_indices.size() >= 2 ? m_match_tri_indices[1] + 1 : 1);
            if (m_match_tri_indices.size() >= 3) {
                int w0 = (int)(m_match_tri_wx * 100 + 0.5);
                int w1 = (int)(m_match_tri_wy * 100 + 0.5);
                int w2 = std::max(0, 100 - w0 - w1);
                m_result.gradient_component_ids.clear();
                std::string weights_str;
                std::vector<unsigned int> match_ids;
                // Only include filaments with actual weight > 0
                if (w0 > 0) { match_ids.push_back((unsigned int)(m_match_tri_indices[0] + 1)); weights_str += std::to_string(w0); }
                if (w1 > 0) { match_ids.push_back((unsigned int)(m_match_tri_indices[1] + 1)); if (!weights_str.empty()) weights_str += "/"; weights_str += std::to_string(w1); }
                if (w2 > 0) { match_ids.push_back((unsigned int)(m_match_tri_indices[2] + 1)); if (!weights_str.empty()) weights_str += "/"; weights_str += std::to_string(w2); }
                m_result.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(match_ids);
                m_result.gradient_component_weights = weights_str;
                if (match_ids.size() >= 3) {
                    m_result.distribution_mode = int(MixedFilament::LayerCycle);
                    m_result.mix_b_percent = 50;
                } else if (match_ids.size() == 2) {
                    m_result.distribution_mode = int(MixedFilament::Simple);
                    int total_w = 0;
                    if (w0 > 0) total_w += w0;
                    if (w1 > 0) total_w += w1;
                    if (w2 > 0) total_w += w2;
                    m_result.mix_b_percent = (total_w > 0) ? (100 * (w1 > 0 ? w1 : w2) / total_w) : 50;
                }
            } else {
                m_result.mix_b_percent = m_match_gradient_selector ? m_match_gradient_selector->value() : 50;
                m_result.gradient_component_ids.clear();
                // Store for constructor detection (Plater skips display for Simple mode)
                m_result.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids({m_result.component_a, m_result.component_b});
                m_result.gradient_component_weights.clear();
            }
        } else {
            m_result.component_a = 1;
            m_result.component_b = 2;
            m_result.mix_b_percent = 50;
            m_result.gradient_component_ids.clear();
            m_result.gradient_component_weights.clear();
        }
        // Compute display_color from all filaments (not just component_a/b)
        {
            int nf = (int)m_match_tri_indices.size();
            if (nf == 2 && m_match_gradient_selector) {
                int ia = std::clamp(m_match_tri_indices[0], 0, (int)m_filament_colours.size() - 1);
                int ib = std::clamp(m_match_tri_indices[1], 0, (int)m_filament_colours.size() - 1);
                int val = m_match_gradient_selector->value();
                m_result.display_color = MixedFilamentManager::blend_color(m_filament_colours[ia], m_filament_colours[ib], 100 - val, val);
            } else if (nf >= 3) {
                wxColour c0 = parse_mixed_color(m_filament_colours[std::clamp(m_match_tri_indices[0], 0, (int)m_filament_colours.size() - 1)]);
                wxColour c1 = parse_mixed_color(m_filament_colours[std::clamp(m_match_tri_indices[1], 0, (int)m_filament_colours.size() - 1)]);
                wxColour c2 = parse_mixed_color(m_filament_colours[std::clamp(m_match_tri_indices[2], 0, (int)m_filament_colours.size() - 1)]);
                int r = (int)(c0.Red()*m_match_tri_wx + c1.Red()*m_match_tri_wy + c2.Red()*m_match_tri_wz + 0.5);
                int g = (int)(c0.Green()*m_match_tri_wx + c1.Green()*m_match_tri_wy + c2.Green()*m_match_tri_wz + 0.5);
                int b = (int)(c0.Blue()*m_match_tri_wx + c1.Blue()*m_match_tri_wy + c2.Blue()*m_match_tri_wz + 0.5);
                m_result.display_color = wxString::Format("#%02X%02X%02X", std::clamp(r,0,255), std::clamp(g,0,255), std::clamp(b,0,255)).ToStdString();
            }
        }
        break;
    }
    case MODE_GRADIENT:
        m_result                   = gradient_editor_entry();
        m_result.distribution_mode = int(MixedFilament::LayerCycle);
        m_result.gradient_component_weights.clear();
        m_result.manual_pattern.clear();
        m_result.mix_b_percent = 50;
        m_result.ratio_a = m_result.ratio_b = 1;
        m_result.local_z_max_sublayers      = 0;
        m_result.gradient_stop_positions    = mixed_gradient_stops(m_result, m_filament_colours.size());
        break;
    }
    m_result.display_color = compute_preview_color();
    m_result.custom = true;
}

void MixedFilamentDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    const auto preview_size = FromDIP(wxSize(PREVIEW_SIZE, PREVIEW_SIZE));
    for (auto* surface : {m_preview_panel, m_ratio_preview_surface, m_cycle_preview_surface,
                          m_match_blend_panel, m_match_target_picker}) {
        if (surface)
            surface->SetMinSize(preview_size);
    }
    if (m_preview_column)
        m_preview_column->SetMinSize(wxSize(FromDIP(PREVIEW_SIZE), -1));
    for (auto* button : m_mode_buttons) {
        button->SetMinSize(FromDIP(wxSize(MODE_BUTTON_WIDTH, MODE_BUTTON_HEIGHT)));
        button->SetCornerRadius(FromDIP(MODE_BUTTON_HEIGHT / 2));
    }
    if (m_decompose_button) {
        m_decompose_button->SetMinSize(FromDIP(wxSize(MODE_BUTTON_WIDTH, MODE_BUTTON_HEIGHT)));
        m_decompose_button->SetCornerRadius(FromDIP(MODE_BUTTON_HEIGHT / 2));
    }
    if (m_btn_cancel && m_btn_confirm) {
        m_btn_cancel->SetMinSize(FromDIP(wxSize(ACTION_WIDTH, ACTION_HEIGHT)));
        m_btn_confirm->SetMinSize(FromDIP(wxSize(ACTION_WIDTH, ACTION_HEIGHT)));
    }
    if (m_swatch_card)
        m_swatch_card->SetMinSize(wxSize(FromDIP(306), -1));
    if (m_swatch_grid_panel)
        m_swatch_grid_panel->rescale();
    for (auto* selector : {m_gradient_selector, m_match_gradient_selector})
        if (selector)
            selector->SetMinSize(FromDIP(wxSize(200, 30)));
    if (m_scrolled_content)
        m_scrolled_content->SetScrollRate(FromDIP(8), FromDIP(8));
    fit_to_display(suggested_rect.GetSize());
    layout_content();
    update_preview();
}

}} // namespace Slic3r::GUI
