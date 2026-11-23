#include "SlicingPipelinePluginCapability.hpp"
#include "SlicingPipelinePluginCapabilityTrampoline.hpp"
#include <pybind11/pybind11.h>
#include <pybind11/cast.h>
#include <pybind11/pytypes.h>
#include "slic3r/plugin/PluginBindingUtils.hpp" // config_value_or_none
#include "libslic3r/libslic3r.h"    // unscale<>, live SCALING_FACTOR
#include "libslic3r/Print.hpp"
#include <string>
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include <memory>

namespace py = pybind11;
namespace Slic3r {


void SlicingPipelinePluginCapability::RegisterBindings(py::module_& module) {
    auto slicing = module.def_submodule("slicing", "Slicing pipeline API (research/experimental).");

    py::enum_<SlicingPipelineStep>(slicing, "Step")
        .value("posSlice", SlicingPipelineStep::posSlice)
        .value("posPerimeters", SlicingPipelineStep::posPerimeters)
        .value("posEstimateCurledExtrusions", SlicingPipelineStep::posEstimateCurledExtrusions)
        .value("posPrepareInfill", SlicingPipelineStep::posPrepareInfill)
        .value("posInfill", SlicingPipelineStep::posInfill)
        .value("posIroning", SlicingPipelineStep::posIroning)
        .value("posContouring", SlicingPipelineStep::posContouring)
        .value("posSupportMaterial", SlicingPipelineStep::posSupportMaterial)
        .value("posDetectOverhangsForLift", SlicingPipelineStep::posDetectOverhangsForLift)
        .value("posSimplifyPath", SlicingPipelineStep::posSimplifyPath)
        .value("psWipeTower", SlicingPipelineStep::psWipeTower)
        .value("psSkirtBrim", SlicingPipelineStep::psSkirtBrim)
        .value("psGCodePostProcess", SlicingPipelineStep::psGCodePostProcess)
        .export_values();
    slicing.attr("PrintStep") = slicing.attr("Step");

    // Scaled integer coordinate -> millimeters. Reads the live SCALING_FACTOR at call
    // time (1e-6 normal, 1e-5 for beds > 2147mm), so it is never cached.
    slicing.def("unscale", [](coord_t v) { return unscale<double>(v); }, py::arg("coord"),
        "Convert a scaled integer coordinate to millimeters (reads the live SCALING_FACTOR).");

    py::class_<SlicingPipelineContext>(slicing, "SlicingPipelineContext")
        .def_readonly("orca_version", &SlicingPipelineContext::orca_version)
        .def_readonly("job_id", &SlicingPipelineContext::job_id,
                      "Host slicing job identifier, empty when no native slice is associated.")
        .def_readonly("plate_index", &SlicingPipelineContext::plate_index,
                      "Zero-based plate index at slice start, or -1 when no native slice is associated.")
        .def_property_readonly("is_print_step", &SlicingPipelineContext::is_print_step)
        .def_readonly("step", &SlicingPipelineContext::step)
        .def_readonly("gcode_path", &SlicingPipelineContext::gcode_path,
                      "Path to the working G-code file, set ONLY at Step.psGCodePostProcess. Edit it in "
                      "place; empty at every other step.")
        .def_readonly("host", &SlicingPipelineContext::host,
                      "Target host at Step.psGCodePostProcess (\"File\", \"OctoPrint\", ...); empty otherwise.")
        .def_readonly("output_name", &SlicingPipelineContext::output_name,
                      "Final output G-code name at Step.psGCodePostProcess (mirrors SLIC3R_PP_OUTPUT_NAME); "
                      "empty otherwise.")
        .def_property_readonly(
            "print",
            [](const SlicingPipelineContext& ctx) -> py::object {
                if (ctx.print == nullptr)
                    return py::none();
                return py::cast(ctx.print, py::return_value_policy::reference);
            },
            "Live print graph, valid only during execute(ctx); None at psGCodePostProcess.")
        .def_property_readonly(
            "object",
            [](const SlicingPipelineContext& ctx) -> py::object {
                if (ctx.object == nullptr)
                    return py::none();
                return py::cast(ctx.object, py::return_value_policy::reference);
            },
            "orca.host.PrintObject for object-scoped steps, or None for print-wide steps. "
            "Valid only during the execute(ctx) call.")
        .def(
            "config_value",
            [](const SlicingPipelineContext& ctx, const std::string& key) -> py::object {
                // In-pipeline steps read the live Print's full config; at psGCodePostProcess (print == null)
                // fall back to the config the export path handed in.
                if (ctx.print != nullptr)
                    return config_value_or_none(ctx.print->full_print_config(), key);
                if (ctx.full_config != nullptr)
                    return config_value_or_none(*ctx.full_config, key);
                return py::none();
            },
            py::arg("key"),
            "serialized value of a resolved (full) print config option for this slice, or "
            "None if absent.")
        .def("cancelled", &SlicingPipelineContext::cancelled);

    py::class_<SlicingPipelinePluginCapability, PluginCapabilityInterface,
               PySlicingPipelinePluginCapabilityTrampoline,
               std::shared_ptr<SlicingPipelinePluginCapability>>(slicing, "SlicingPipelineCapabilityBase")
        .def(py::init<>())
        .def("get_type", &SlicingPipelinePluginCapability::get_type)
        .def("execute", &SlicingPipelinePluginCapability::execute);
}

} // namespace Slic3r
