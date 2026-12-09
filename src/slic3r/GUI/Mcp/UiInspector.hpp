#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>

class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

struct WidgetMatch
{
    wxWindow*   window = nullptr;
    std::string locator;
    std::string cls;
    std::string label;
};

nlohmann::json inspect_widget_tree(wxWindow* root, const std::string& query, bool include_hidden, std::size_t max_nodes);

WidgetMatch find_widget(wxWindow* root, const std::string& locator, const std::string& label_query);

bool trigger_widget_click(wxWindow* win, std::string& error_out);

bool apply_widget_value(wxWindow* win, const nlohmann::json& value, std::string& applied_summary, std::string& error_out);

}}} // namespace Slic3r::GUI::Mcp
