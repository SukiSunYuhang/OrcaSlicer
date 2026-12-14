#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

class wxMenuBar;
class wxMenuItem;
class wxWebView;
class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

struct WidgetMatch
{
    wxWindow*   window = nullptr;
    std::string locator;
    std::string cls;
    std::string label;
};

struct WebViewEntry
{
    std::size_t index = 0;
    wxWebView*  view  = nullptr;
    int         id    = 0;
    std::string name;
    std::string title;
    std::string url;
    bool        shown  = false;
    int         x      = 0;
    int         y      = 0;
    int         width  = 0;
    int         height = 0;
};

nlohmann::json inspect_widget_tree(wxWindow* root, const std::string& query, bool include_hidden, std::size_t max_nodes);

nlohmann::json inspect_ui_targets(wxWindow* root, const std::string& target, const std::string& query, bool include_hidden,
                                  std::size_t max_nodes);

std::vector<WebViewEntry> enumerate_webviews(wxWindow* root = nullptr, bool include_hidden = true);

wxMenuItem* find_menubar_item(wxMenuBar* bar, const std::string& path_or_label, std::optional<int> id, std::string& matched_path);

WidgetMatch find_widget(wxWindow* root, const std::string& locator, const std::string& label_query);

bool trigger_widget_click(wxWindow* win, std::string& error_out);

bool apply_widget_value(wxWindow* win, const nlohmann::json& value, std::string& applied_summary, std::string& error_out);

}}} // namespace Slic3r::GUI::Mcp
