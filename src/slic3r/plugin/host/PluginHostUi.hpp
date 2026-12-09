#pragma once

#include <string>

namespace pybind11 { class module_; }

namespace Slic3r {

void register_host_ui(pybind11::module_& host);
void close_host_ui_for_plugin(const std::string& plugin_key);
void set_host_ui_visible_for_capability(const std::string& plugin_key, const std::string& capability, bool visible);

// Only the developer Host API Browser menu entry remains gated on ORCA_WIDGET_INSPECTOR.
#ifdef ORCA_WIDGET_INSPECTOR
void open_host_api_browser();
inline constexpr bool host_api_browser_enabled() { return true; }
#else
inline void open_host_api_browser() {}
inline constexpr bool host_api_browser_enabled() { return false; }
#endif

} // namespace Slic3r
