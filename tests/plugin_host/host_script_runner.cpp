#include "host_script_runner.hpp"

#include <memory>

#include <pybind11/embed.h>

namespace py = pybind11;

// libslic3r_gui is a static library. Referencing this symbol keeps
// PythonPluginBridge.cpp, where the embedded orca module is registered.
extern "C" PyObject* pybind11_init_impl_orca();

namespace {

const auto keep_orca_module = &pybind11_init_impl_orca;

void ensure_interpreter()
{
    if (Py_IsInitialized())
        return;

    static std::unique_ptr<py::scoped_interpreter> interpreter;
    interpreter = std::make_unique<py::scoped_interpreter>();
}

} // namespace

HostScriptResult run_host_script(const std::filesystem::path& script)
{
    (void) keep_orca_module;
    ensure_interpreter();

    HostScriptResult result;
    py::module_ orca = py::module_::import("orca");
    py::module_ sys = py::module_::import("sys");
    py::module_ io = py::module_::import("io");
    py::object buffer = io.attr("StringIO")();
    py::object previous_stdout = sys.attr("stdout");
    sys.attr("stdout") = buffer;

    py::dict globals = py::globals();
    globals["orca"] = orca;
    try {
        py::eval_file(script.string(), globals);
        result.output = buffer.attr("getvalue")().cast<std::string>();
    } catch (const py::error_already_set& exception) {
        result.error = exception.what();
        try {
            result.output = buffer.attr("getvalue")().cast<std::string>();
        } catch (const py::error_already_set&) {
        }
    }

    sys.attr("stdout") = previous_stdout;
    return result;
}
