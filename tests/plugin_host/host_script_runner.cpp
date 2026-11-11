#include "host_script_runner.hpp"

#include "host_fixture.hpp"

#include <fstream>
#include <iterator>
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

    // The embedded module's static registrar can be dropped by the linker.
    // Register the init function directly, before the interpreter starts.
    if (PyImport_AppendInittab("orca", pybind11_init_impl_orca) != 0)
        throw std::runtime_error("Could not register the embedded orca module");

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
    sys.attr("path").attr("insert")(0, script.parent_path().string());
    try {
        std::ifstream source_file(script);
        const std::string source((std::istreambuf_iterator<char>(source_file)), std::istreambuf_iterator<char>());
        if (source.find("fixture_") != std::string::npos)
            inject_host_fixture(globals);
        py::eval_file(script.string(), globals);
        result.output = buffer.attr("getvalue")().cast<std::string>();
    } catch (const py::error_already_set& exception) {
        result.error = exception.what();
        try {
            result.output = buffer.attr("getvalue")().cast<std::string>();
        } catch (const py::error_already_set&) {
        }
    } catch (const std::exception& exception) {
        result.error = exception.what();
    }

    sys.attr("stdout") = previous_stdout;
    return result;
}
