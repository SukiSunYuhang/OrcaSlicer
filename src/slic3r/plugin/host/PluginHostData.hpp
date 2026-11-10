#pragma once

#include <pybind11/pybind11.h>

namespace Slic3r {

// orca.host geometry already used by the Polygon probe, plus the slicing graph a
// pipeline plugin reads and writes during execute(ctx).
void register_host_data(pybind11::module_& host);

} // namespace Slic3r
