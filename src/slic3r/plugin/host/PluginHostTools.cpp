#include "PluginHostTools.hpp"

#include "libslic3r_automation/CommandCatalog.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/McpPluginCaller.hpp"
#include "slic3r/GUI/Mcp/NativeCommands.hpp"
#include "slic3r/plugin/PluginJsonPy.hpp"

#include <nlohmann/json.hpp>
#include <pybind11/eval.h>
#include <pybind11/gil.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <string>
#include <vector>

namespace py = pybind11;

namespace Slic3r {
namespace {

py::object get_tool_error_class(const py::module_& tools_mod)
{
    if (py::hasattr(tools_mod, "ToolError"))
        return tools_mod.attr("ToolError");
    return py::module_::import("builtins").attr("RuntimeError");
}

[[noreturn]] void raise_tool_error(const py::module_& tools_mod, const std::string& message,
                                   const std::string& code, const nlohmann::json& data = nlohmann::json::object())
{
    const py::object cls     = get_tool_error_class(tools_mod);
    const py::object py_data = data.is_object() ? json_to_py(data) : py::dict();
    py::object       err     = cls(message, code, py_data);
    PyErr_SetObject(cls.ptr(), err.ptr());
    throw py::error_already_set();
}

} // namespace

void register_host_tools(pybind11::module_& host)
{
    auto tools = host.def_submodule("tools", "Inspect and invoke Snapmaker Orca automation tools");

    py::exec(R"py(
class ToolError(RuntimeError):
    def __init__(self, message, code="tool_error", data=None):
        super().__init__(message)
        self.code = code
        self.data = dict(data) if isinstance(data, dict) else {}
)py",
             tools.attr("__dict__"));

    tools.def(
        "list",
        [](const std::string& group) -> py::list {
            const auto& catalog = GUI::Mcp::NativeCommands::instance();
            py::list    out;
            auto append_cmd = [&](const Automation::NativeCommand& cmd) {
                if (!group.empty() && cmd.group != group)
                    return;
                out.append(json_to_py(nlohmann::json{
                    {"name", cmd.key},
                    {"title", cmd.title},
                    {"group", cmd.group},
                    {"description", cmd.description},
                    {"listed", cmd.listed},
                    {"read_only", cmd.read_only},
                }));
            };
            for (const auto& cmd : catalog.commands())
                append_cmd(cmd);
            for (const auto& cmd : catalog.source_commands()) {
                if (cmd)
                    append_cmd(*cmd);
            }
            return out;
        },
        py::arg("group") = std::string{},
        "List registered MCP automation tools (optionally filtered by group).");

    tools.def(
        "describe",
        [tools](const std::string& name) -> py::object {
            const auto& catalog = GUI::Mcp::NativeCommands::instance();
            const auto  cmd     = catalog.lookup(name);
            if (!cmd) {
                raise_tool_error(tools, catalog.unknown_command(name, true), "unknown_tool",
                                 nlohmann::json{{"did_you_mean", catalog.similar(name)}});
            }
            return json_to_py(Automation::command_reference(*cmd));
        },
        py::arg("name"),
        "Return full metadata and schema for the named MCP tool.");

    tools.def(
        "call",
        [tools](const std::string& name, py::object arguments) -> py::object {
            nlohmann::json args_json = nlohmann::json::object();
            if (!arguments.is_none()) {
                if (!py::isinstance<py::dict>(arguments)) {
                    raise_tool_error(tools, "orca.host.tools.call() arguments must be a dict or None", "invalid_arguments");
                }
                args_json = py_to_json(arguments);
            }

            Automation::ToolResult res;
            {
                py::gil_scoped_release release;
                res = GUI::Mcp::call_tool_from_plugin(name, args_json);
            }

            if (res.is_error) {
                const std::string code = (res.data.is_object() && res.data.contains("code") && res.data["code"].is_string())
                                             ? res.data["code"].get<std::string>()
                                             : std::string("tool_error");
                raise_tool_error(tools, res.message.empty() ? "Tool call failed" : res.message, code, res.data);
            }
            return json_to_py(res.data);
        },
        py::arg("name"),
        py::arg("arguments") = py::none(),
        "Invoke a Snapmaker Orca MCP tool by name with a dict of arguments.");
}

} // namespace Slic3r
