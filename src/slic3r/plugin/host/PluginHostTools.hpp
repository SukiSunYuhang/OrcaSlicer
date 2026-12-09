#pragma once

#include <pybind11/pybind11.h>

namespace Slic3r {

void register_host_tools(pybind11::module_& host);

} // namespace Slic3r
