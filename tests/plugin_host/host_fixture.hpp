#pragma once

#include <pybind11/pybind11.h>

// Puts a cube, its print, one layer with an empty region, and a small
// extrusion tree into the script globals. Scripts that need a layer fill
// the region themselves before calling make_slices.
void inject_host_fixture(pybind11::dict& globals);
