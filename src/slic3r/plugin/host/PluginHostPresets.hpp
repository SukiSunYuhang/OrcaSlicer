#pragma once

#include <pybind11/pybind11.h>

namespace Slic3r {

void register_preset_updates(pybind11::module_& host);

} // namespace Slic3r
