#pragma once

// The implementation is a source file only when SLIC3R_WIDGET_INSPECTOR is on.
// Otherwise these are empty stand-ins, so the rest of the program still links.
#ifdef ORCA_WIDGET_INSPECTOR

#include <pybind11/pybind11.h>

namespace Slic3r {

void register_host_ui(pybind11::module_& host);
void open_host_api_browser();
inline constexpr bool host_api_browser_enabled() { return true; }

} // namespace Slic3r

#else

namespace Slic3r {

template <class HostModule>
inline void register_host_ui(HostModule&) {}
inline void open_host_api_browser() {}
inline constexpr bool host_api_browser_enabled() { return false; }

} // namespace Slic3r

#endif
