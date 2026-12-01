#include "MixedFilamentHubPage.hpp"

#include "I18N.hpp"
#include "MFDTheme.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/TabCtrl.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <wx/dcbuffer.h>
#include <wx/dialog.h>
#include <wx/display.h>
#include <wx/event.h>
#include <wx/graphics.h>
#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

namespace Slic3r::GUI {

static constexpr std::array<MixHubPage, 3> TOP_TAB_PAGES{MixHubPage::Ratio, MixHubPage::Decompose, MixHubPage::Cmyw};

static void bind_caption_drag(wxWindow* surface, wxDialog* dialog)
{
    auto anchor = std::make_shared<wxPoint>();
    surface->Bind(wxEVT_LEFT_DOWN, [surface, dialog, anchor](wxMouseEvent& event) {
        if (!wxWindow::GetCapture()) {
            *anchor = surface->ClientToScreen(event.GetPosition()) - dialog->GetPosition();
            surface->CaptureMouse();
        }
    });
    surface->Bind(wxEVT_MOTION, [surface, dialog, anchor](wxMouseEvent& event) {
        if (surface->HasCapture() && event.Dragging())
            dialog->Move(surface->ClientToScreen(event.GetPosition()) - *anchor);
    });
    surface->Bind(wxEVT_LEFT_UP, [surface](wxMouseEvent&) {
        if (surface->HasCapture())
            surface->ReleaseMouse();
    });
    surface->Bind(wxEVT_MOUSE_CAPTURE_LOST, [](wxMouseCaptureLostEvent&) {});
}

wxPanel* make_mix_hub_caption(wxDialog* dialog)
{
    auto*          caption = new wxPanel(dialog, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    const wxColour caption_color("#ECF3F6");
    const wxColour background = StateColor::darkModeColorFor(caption_color);
    const int      height     = caption->FromDIP(48);
    const int      edge       = caption->FromDIP(46);
    MFDTheme::apply_window(caption, background);
    caption->SetMinSize(wxSize(-1, height));

    auto* caption_row = new wxBoxSizer(wxHORIZONTAL);
    auto* title       = new Label(caption, Label::Body_16, dialog->GetTitle(), wxALIGN_CENTRE_HORIZONTAL);
    MFDTheme::apply_text(title, MFDTheme::primary_text(), background);
    auto* close = new Button(caption, wxEmptyString, "im_text_search_close", wxBORDER_NONE, 16, wxID_CLOSE);
    close->SetMinSize(caption->FromDIP(wxSize(32, 32)));
    close->SetPaddingSize(wxSize(0, 0));
    close->SetBackgroundColor(
        StateColor(std::make_pair(wxColour("#EEEEEE"), int(StateColor::Hovered)), std::make_pair(caption_color, int(StateColor::Normal))));
    close->SetBorderColor(
        StateColor(std::make_pair(wxColour("#242424"), int(StateColor::Focused)), std::make_pair(caption_color, int(StateColor::Normal))));
    close->SetName(_L("Close"));
    close->SetToolTip(_L("Close"));
    close->Bind(wxEVT_BUTTON, [dialog](wxCommandEvent&) { dialog->Close(); });
    caption_row->AddSpacer(edge);
    caption_row->Add(title, 1, wxALIGN_CENTER_VERTICAL);
    caption_row->Add(close, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, edge - caption->FromDIP(32));
    caption->SetSizer(caption_row);
    dialog->Bind(wxEVT_SHOW, [dialog, title](wxShowEvent& event) {
        if (event.IsShown())
            title->SetLabel(dialog->GetTitle());
        event.Skip();
    });
    dialog->Bind(wxEVT_CHAR_HOOK, [dialog](wxKeyEvent& event) {
        if (event.GetKeyCode() == WXK_ESCAPE)
            dialog->Close();
        else
            event.Skip();
    });
    bind_caption_drag(caption, dialog);
    bind_caption_drag(title, dialog);
    return caption;
}

static void round_mix_hub_frame(wxDialog& dialog)
{
    const wxSize size     = dialog.GetSize();
    auto*        renderer = wxGraphicsRenderer::GetDefaultRenderer();
    if (!renderer || size.x <= 0 || size.y <= 0)
        return;
    wxGraphicsPath outline = renderer->CreatePath();
    outline.AddRoundedRectangle(0, 0, size.x, size.y, dialog.FromDIP(18));
    dialog.SetShape(outline);
}

bool confirm_add_second_mix_filament(wxWindow* parent)
{
    wxDialog dialog(parent, wxID_ANY, _L("Add Mixed Filament"), wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFRAME_SHAPED);
    MFDTheme::apply_window(&dialog);
    const int    display_index = wxDisplay::GetFromWindow(parent);
    const wxSize display       = wxDisplay(display_index == wxNOT_FOUND ? 0 : display_index).GetClientArea().GetSize();
    const int    margin        = dialog.FromDIP(24);
    const int    width         = std::max(1, std::min(dialog.FromDIP(720), display.x - 2 * margin));
    auto*        layout        = new wxBoxSizer(wxVERTICAL);
    layout->Add(make_mix_hub_caption(&dialog), 0, wxEXPAND);
    auto* message = new Label(&dialog, Label::Body_14,
                              _L("Color mixing needs at least two filaments. There is only one in your list. Add another filament now?"));
    MFDTheme::apply_text(message);
    message->Wrap(std::max(1, width - 2 * margin));
    layout->Add(message, 0, wxEXPAND | wxALL, margin);
    layout->AddStretchSpacer();
    auto* actions = new DialogButtons(&dialog, {"Cancel", "Confirm"});
    auto* confirm = actions->GetCONFIRM();
    auto* cancel  = actions->GetCANCEL();
    cancel->SetBackgroundColor(
        StateColor(std::make_pair(wxColour("#F4F4F4"), int(StateColor::Hovered)), std::make_pair(*wxWHITE, int(StateColor::Normal))));
    cancel->SetBorderColor(StateColor(std::make_pair(wxColour("#4A4A4A"), int(StateColor::Focused)),
                                      std::make_pair(wxColour("#D1D5DC"), int(StateColor::Normal))));
    const wxSize action_size = dialog.FromDIP(wxSize(120, 38));
    confirm->SetMinSize(action_size);
    cancel->SetMinSize(action_size);
    confirm->Bind(wxEVT_BUTTON, [&dialog](wxCommandEvent&) { dialog.EndModal(wxID_OK); });
    cancel->Bind(wxEVT_BUTTON, [&dialog](wxCommandEvent&) { dialog.EndModal(wxID_CANCEL); });
    layout->Add(actions, 0, wxEXPAND | wxBOTTOM | wxRIGHT, dialog.FromDIP(20));
    dialog.SetSizer(layout);
    dialog.SetClientSize(width, std::max(layout->GetMinSize().y, std::min(dialog.FromDIP(292), display.y - 2 * margin)));
    round_mix_hub_frame(dialog);
    dialog.CentreOnParent();
    confirm->SetFocus();
    return dialog.ShowModal() == wxID_OK;
}

static wxPanel* make_mix_home_preview(wxWindow* parent, MixHubPage page)
{
    auto* preview = new wxPanel(parent, wxID_ANY, wxDefaultPosition, parent->FromDIP(wxSize(170, 146)));
    preview->SetMinSize(parent->FromDIP(wxSize(1, 146)));
    preview->SetBackgroundStyle(wxBG_STYLE_PAINT);
    preview->Bind(wxEVT_PAINT, [preview, page](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(preview);
        dc.SetBackground(wxBrush(preview->GetParent()->GetBackgroundColour()));
        dc.Clear();
        std::unique_ptr<wxGraphicsContext> graphic(wxGraphicsContext::Create(dc));
        if (!graphic)
            return;

        const double scale = std::min(preview->GetClientSize().x / 230.0, preview->GetClientSize().y / 140.0);
        if (scale <= 0)
            return;
        graphic->Translate((preview->GetClientSize().x - 230 * scale) / 2, 0);
        graphic->Scale(scale, scale);
        const wxColour teal("#00A4A0"), pale("#BDE9E9"), connector("#009DCA");
        const wxColour light_fill = StateColor::darkModeColorFor(wxColour("#F1F1F1"));
        const auto     fill       = [&graphic](double x, double y, double w, double h, const wxColour& color, double radius = 0) {
            graphic->SetPen(*wxTRANSPARENT_PEN);
            graphic->SetBrush(wxBrush(color));
            graphic->DrawRoundedRectangle(x, y, w, h, radius);
        };
        const auto caption = [&graphic](const wxString& label, double x, double y, const wxColour& color) {
            graphic->SetFont(Label::Body_12, color);
            graphic->DrawText(label, x, y);
        };
        if (page == MixHubPage::Ratio) {
            graphic->SetPen(*wxTRANSPARENT_PEN);
            graphic->SetBrush(graphic->CreateLinearGradientBrush(0, 0, 230, 0, light_fill, teal));
            graphic->DrawRectangle(0, 0, 230, 52);
            graphic->SetPen(wxPen(MFDTheme::secondary_text(), 1));
            graphic->StrokeLine(72, 0, 72, 52);
            graphic->SetPen(wxPen(*wxWHITE, 2));
            graphic->StrokeLine(74, 0, 74, 52);
            fill(0, 62, 19, 19, light_fill);
            fill(69, 62, 19, 19, teal);
            caption("1", 6, 64, MFDTheme::primary_text());
            caption("73%", 25, 64, MFDTheme::primary_text());
            caption("2", 75, 64, *wxWHITE);
            caption("27%", 94, 64, MFDTheme::primary_text());
        } else if (page == MixHubPage::Decompose) {
            graphic->SetPen(wxPen(MFDTheme::input_border(), 1));
            graphic->SetBrush(wxBrush(MFDTheme::card_background()));
            graphic->DrawRoundedRectangle(0.5, 0.5, 229, 50, 8);
            fill(5, 5, 55, 41, pale);
            caption("Hex:  #72AD8C", 82, 16, MFDTheme::primary_text());
            graphic->SetPen(wxPen(connector, 2));
            graphic->StrokeLine(112, 51, 112, 98);
            fill(1, 96, 228, 42, light_fill, 4);
            fill(163, 96, 66, 42, teal, 4);
            fill(163, 96, 4, 42, teal);
            caption("73%", 74, 108, MFDTheme::primary_text());
            caption("27%", 182, 108, *wxWHITE);
        } else {
            graphic->SetPen(wxPen(MFDTheme::input_border(), 1));
            graphic->SetBrush(wxBrush(MFDTheme::card_background()));
            graphic->DrawRoundedRectangle(0.5, 4, 229, 51, 8);
            const std::array<wxColour, 4> palette{wxColour("#00BAEA"), wxColour("#F23794"), wxColour("#FAE426"), wxColour("#F1EFEE")};
            for (size_t index = 0; index < palette.size(); ++index)
                fill(5 + 55 * index, 9, 54, 41, palette[index], index == 0 || index == 3 ? 3 : 0);
            graphic->SetPen(wxPen(connector, 2));
            wxGraphicsPath arcs = graphic->CreatePath();
            arcs.MoveToPoint(27, 51);
            arcs.AddCurveToPoint(27, 70, 33, 84, 43, 96);
            arcs.MoveToPoint(82, 51);
            arcs.AddQuadCurveToPoint(72, 80, 43, 96);
            arcs.MoveToPoint(27, 51);
            arcs.AddQuadCurveToPoint(62, 90, 111, 96);
            arcs.MoveToPoint(193, 51);
            arcs.AddQuadCurveToPoint(163, 91, 111, 96);
            arcs.MoveToPoint(139, 51);
            arcs.AddQuadCurveToPoint(150, 80, 181, 96);
            arcs.MoveToPoint(193, 51);
            arcs.AddQuadCurveToPoint(196, 77, 181, 96);
            graphic->StrokePath(arcs);
            fill(21, 96, 55, 42, wxColour("#7F6BBB"));
            fill(89, 96, 55, 42, wxColour("#6CD9ED"));
            fill(160, 96, 55, 42, wxColour("#FCF270"));
        }
    });
    return preview;
}

std::optional<MixHubPage> choose_initial_mix_page(wxWindow* parent, bool full_spectrum_available)
{
    wxDialog dialog(parent, wxID_ANY, _L("Add Mixed Filament"), wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFRAME_SHAPED);
    MFDTheme::apply_window(&dialog, StateColor::darkModeColorFor(wxColour("#F8F7F7")));
    auto* layout = new wxBoxSizer(wxVERTICAL);
    layout->Add(make_mix_hub_caption(&dialog), 0, wxEXPAND);
    const int    display_index = wxDisplay::GetFromWindow(parent);
    const wxSize display       = wxDisplay(display_index == wxNOT_FOUND ? 0 : display_index).GetClientArea().GetSize();
    const int    margin = dialog.FromDIP(20), gap = dialog.FromDIP(20);
    const int    width       = std::max(1, std::min(dialog.FromDIP(1020), display.x - 2 * margin));
    const int    height      = std::max(1, std::min(dialog.FromDIP(596), display.y - 2 * margin));
    const bool   stack_cards = width < dialog.FromDIP(610);
    const int    card_width  = stack_cards ? width - 2 * margin : (width - 2 * margin - 2 * gap) / 3;
    auto*        viewport    = new wxScrolledWindow(&dialog, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    MFDTheme::apply_window(viewport, dialog.GetBackgroundColour());
    viewport->SetMinSize(wxSize(1, 1));
    viewport->SetScrollRate(0, dialog.FromDIP(8));
    auto*                     cards = new wxBoxSizer(stack_cards ? wxVERTICAL : wxHORIZONTAL);
    std::optional<MixHubPage> selected;
    const auto                add_card = [&](const wxString& title, const wxString& description, MixHubPage page, bool enabled) {
        auto*          card       = new StaticBox(viewport, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
        const wxColour background = MFDTheme::card_background();
        MFDTheme::apply_window(card, background);
        card->SetBackgroundColor(StateColor(*wxWHITE));
        card->SetBorderColor(StateColor(wxColour("#EEEEEE")));
        card->SetCornerRadius(dialog.FromDIP(12));
        auto* column = new wxBoxSizer(wxVERTICAL);
        auto* button = new Button(card, title);
        button->SetFont(card_width >= dialog.FromDIP(240) ? Label::Head_24 : Label::Head_18);
        button->SetPaddingSize(wxSize(0, 0));
        button->SetMinSize(wxSize(-1, dialog.FromDIP(36)));
        button->SetCornerRadius(dialog.FromDIP(4));
        button->Enable(enabled);
        button->SetBackgroundColor(
            StateColor(std::make_pair(wxColour("#EEEEEE"), int(StateColor::Hovered)), std::make_pair(*wxWHITE, int(StateColor::Normal))));
        button->SetBorderColor(
            StateColor(std::make_pair(wxColour("#4A4A4A"), int(StateColor::Focused)), std::make_pair(*wxWHITE, int(StateColor::Normal))));
        button->SetTextColor(StateColor(wxColour(enabled ? "#242424" : "#8F8F8F")));
        const auto choose = [&dialog, &selected, page]() {
            if (selected || !dialog.IsModal())
                return;
            selected = page;
            dialog.EndModal(wxID_OK);
        };
        button->Bind(wxEVT_BUTTON, [choose](wxCommandEvent&) { choose(); });
        auto* description_label = new Label(card, Label::Body_14, description, wxALIGN_CENTRE_HORIZONTAL);
        MFDTheme::apply_text(description_label, MFDTheme::secondary_text(), background);
        description_label->Wrap(std::max(dialog.FromDIP(100), card_width - dialog.FromDIP(50)));
        description_label->SetMinSize(wxSize(1, std::max(description_label->GetBestSize().y, dialog.FromDIP(52))));
        auto* preview = make_mix_home_preview(card, page);
        if (enabled) {
            for (wxWindow* surface : std::array<wxWindow*, 3>{card, description_label, preview}) {
                surface->Bind(wxEVT_LEFT_UP, [choose](wxMouseEvent&) { choose(); });
                surface->SetCursor(wxCursor(wxCURSOR_HAND));
            }
        }
        column->AddStretchSpacer();
        column->Add(button, 0, wxALIGN_CENTER_HORIZONTAL | wxBOTTOM, dialog.FromDIP(14));
        column->Add(description_label, 0, wxEXPAND | wxLEFT | wxRIGHT, dialog.FromDIP(14));
        column->AddSpacer(dialog.FromDIP(30));
        column->Add(preview, 0, wxEXPAND | wxLEFT | wxRIGHT, dialog.FromDIP(38));
        column->AddStretchSpacer();
        card->SetSizer(column);
        if (cards->GetItemCount() != 0)
            cards->AddSpacer(gap);
        cards->Add(card, stack_cards ? 0 : 1, wxEXPAND);
    };
    add_card(_L("Custom Mixing"), _L("Mix different colors from your filament list to create more colors."), MixHubPage::Ratio, true);
    add_card(_L("Specified Colors"), _L("Choose a color and get a mixing recipe based on your filaments."), MixHubPage::Decompose, true);
    add_card(_L("CMYW / CMYG"),
             full_spectrum_available ? _L("Match 2,000+ colors with the official Snapmaker CMYW filament set.") :
                                       _L("Full Spectrum filaments are unavailable for the current nozzle."),
             MixHubPage::Cmyw, full_spectrum_available);
    auto* scroll_layout = new wxBoxSizer(wxVERTICAL);
    scroll_layout->Add(cards, 1, wxEXPAND | wxALL, margin);
    viewport->SetSizer(scroll_layout);
    layout->Add(viewport, 1, wxEXPAND);
    dialog.SetSizer(layout);
    dialog.SetClientSize(wxSize(width, height));
    dialog.Layout();
    viewport->FitInside();
    round_mix_hub_frame(dialog);
    dialog.CentreOnParent();
    dialog.ShowModal();
    return selected;
}

MixHubTopTabs make_mix_hub_top_tabs(wxWindow* parent, bool full_spectrum_available, const std::function<void(MixHubPage)>& select)
{
    MixHubTopTabs tabs;
    tabs.panel            = new wxPanel(parent);
    const auto background = StateColor::darkModeColorFor(wxColour("#F4F4F4"));
    MFDTheme::apply_window(tabs.panel, background);
    const int height  = tabs.panel->FromDIP(48);
    const int width   = std::max(parent->GetClientSize().x, tabs.panel->FromDIP(400));
    auto*     control = tabs.control = new TabCtrl(tabs.panel, wxID_ANY, wxDefaultPosition, wxSize(width, height),
                                                   wxBORDER_NONE | wxTAB_TRAVERSAL);
    MFDTheme::apply_window(control, background);
    control->SetBorderColor(wxColour("#EBEBEB"));
    control->SetBorderWidth(control->FromDIP(1));
    control->SetMinSize(wxSize(-1, height));
    control->SetFont(Label::Body_14);

    const std::array<wxString, 3> labels{_L("Custom Mixing"), _L("Specified Colors"), _L("CMYW / CMYG")};
    const size_t                  count = full_spectrum_available ? TOP_TAB_PAGES.size() : TOP_TAB_PAGES.size() - 1;
    for (size_t index = 0; index < count; ++index)
        control->AppendItem(labels[index]);

    auto* layout = new wxBoxSizer(wxVERTICAL);
    layout->Add(control, 0, wxEXPAND);
    tabs.panel->SetSizer(layout);
    tabs.update(MixHubPage::Ratio);
    control->Bind(wxEVT_TAB_SEL_CHANGED, [control, select](wxCommandEvent&) {
        const int index = control->GetSelection();
        if (index >= 0 && static_cast<unsigned int>(index) < control->GetCount())
            select(TOP_TAB_PAGES[index]);
    });
    control->Bind(wxEVT_DPI_CHANGED, [control](wxDPIChangedEvent& event) {
        control->SetMinSize(wxSize(-1, control->FromDIP(48)));
        control->SetBorderWidth(control->FromDIP(1));
        control->Rescale();
        event.Skip();
    });
    return tabs;
}

void MixHubTopTabs::update(MixHubPage page, bool enabled)
{
    if (!control)
        return;

    unsigned int selected = 0;
    if (page == MixHubPage::Decompose || page == MixHubPage::Match)
        selected = 1;
    else if ((page == MixHubPage::Cmyw || page == MixHubPage::Cmyg) && control->GetCount() == TOP_TAB_PAGES.size())
        selected = 2;
    for (unsigned int index = 0; index < control->GetCount(); ++index) {
        const bool active = index == selected;
        if (control->GetItemBold(index) != active)
            control->SetItemBold(index, active);
        control->SetItemTextColour(index, StateColor(std::make_pair(wxColour("#8F8F8F"), int(StateColor::Disabled)),
                                                     std::make_pair(wxColour("#242424"), int(StateColor::Focused)),
                                                     std::make_pair(wxColour(active ? "#007C70" : "#4A4A4A"), int(StateColor::Normal))));
    }
    // SelectItem also emits the event used for pointer and keyboard navigation.
    wxEventBlocker block_selection(control, wxEVT_TAB_SEL_CHANGED);
    control->SelectItem(static_cast<int>(selected));
    control->Enable(enabled);
    control->Refresh();
}

} // namespace Slic3r::GUI
