#include <catch2/catch_test_macros.hpp>

#include "libslic3r/Utils.hpp"
#include "libslic3r_automation/ActivityLog.hpp"
#include "libslic3r_automation/CommandCatalog.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "libslic3r_automation/JobRegistry.hpp"
#include "libslic3r_automation/McpCore.hpp"
#include "libslic3r_automation/UiInvoker.hpp"
#include "slic3r/GUI/Mcp/McpPluginCaller.hpp"
#include "slic3r/GUI/Mcp/NativeCommands.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginFsUtils.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PluginOperations.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>
#include <pybind11/embed.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Automation;
namespace fs = boost::filesystem;
namespace py = pybind11;

namespace {

class ScopedMessagePromptHook
{
public:
    explicit ScopedMessagePromptHook(PluginAuditManager::PermissionMessagePrompt prompt)
    {
        PluginAuditManager::set_permission_message_prompt_for_testing(std::move(prompt));
    }
    ~ScopedMessagePromptHook() { PluginAuditManager::set_permission_message_prompt_for_testing(nullptr); }

    ScopedMessagePromptHook(const ScopedMessagePromptHook&)            = delete;
    ScopedMessagePromptHook& operator=(const ScopedMessagePromptHook&) = delete;
};

class ScopedCallerHook
{
public:
    explicit ScopedCallerHook(ToolCaller* caller, std::optional<bool> ui_thread = false)
    {
        GUI::Mcp::set_plugin_tool_caller_for_testing(caller);
        GUI::Mcp::set_ui_thread_override_for_testing(ui_thread);
    }
    ~ScopedCallerHook()
    {
        GUI::Mcp::set_plugin_tool_caller_for_testing(nullptr);
        GUI::Mcp::set_ui_thread_override_for_testing(std::nullopt);
    }
};

class DirectDispatcher final : public UiDispatcher
{
public:
    void       post(std::function<void()> fn) override { std::thread(std::move(fn)).detach(); }
    bool       is_ui_thread() const override { return false; }
    bool       is_closing() const override { return false; }
    GuardState guard_state() const override { return GuardState{}; }
};

class EchoCaller final : public ToolCaller
{
public:
    ToolResult call(const std::string& tool, const nlohmann::json& args, const CallOrigin& origin) override
    {
        last_tool   = tool;
        last_source = origin.source;
        last_client = origin.client;
        return ToolResult::ok({{"tool", tool}, {"echo_args", args}});
    }

    std::string last_tool;
    std::string last_source;
    std::string last_client;
};

struct McpPluginFixture
{
    McpPluginFixture()
    {
        prev_data = data_dir();
        root      = fs::temp_directory_path() / fs::unique_path("orca-mcp-plugin-test-%%%%-%%%%-%%%%");
        fs::create_directories(root);
        set_data_dir(root.string());

        PluginManager& mgr = PluginManager::instance();
        if (!mgr.initialize())
            throw std::runtime_error("PluginManager::initialize failed");
        mgr.discover_plugins(false, true);
    }

    ~McpPluginFixture()
    {
        PluginManager::instance().shutdown();
        set_data_dir(prev_data);
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }

    PluginDescriptor install_py_plugin(const std::string& filename, const std::string& code)
    {
        const fs::path src = root / filename;
        {
            std::ofstream ofs(src.string());
            ofs << code;
        }
        PluginDescriptor desc;
        std::string      err;
        REQUIRE(PluginManager::instance().install_plugin(src, desc, err));
        INFO("install error: " << err);
        PluginManager::instance().rescan_plugins();
        return desc;
    }

    fs::path    root;
    std::string prev_data;
};

McpPluginFixture& shared_fixture()
{
    static McpPluginFixture f;
    return f;
}

} // namespace

TEST_CASE("orca.host.tools.call enforces tools permission, UI thread guard, and persists approval", "[plugin_mcp]")
{
    McpPluginFixture& fx = shared_fixture();
    const PluginDescriptor desc = fx.install_py_plugin(
        "probe_tools_perm.py",
        "# /// script\n"
        "# requires-python = \">=3.12\"\n"
        "# dependencies = []\n"
        "# [tool.orcaslicer.plugin]\n"
        "# name = \"Probe Tools Perm\"\n"
        "# version = \"0.1.0\"\n"
        "# description = \"Test tools permission.\"\n"
        "# ///\n"
        "import orca\n"
        "@orca.plugin\n"
        "class Pkg(orca.base):\n"
        "    def register_capabilities(self):\n"
        "        pass\n");

    EchoCaller caller;

    // 1. UI thread guard must block synchronous invocation cleanly.
    {
        ScopedCallerHook caller_hook(&caller, /*ui_thread=*/true);
        PythonGILState   gil;
        REQUIRE(gil);
        ScopedPluginAuditContext scope(desc.plugin_key);

        py::module_ tools_mod = py::module_::import("orca").attr("host").attr("tools");
        bool        caught    = false;
        std::string code;
        try {
            tools_mod.attr("call")("app_state", py::dict());
        } catch (py::error_already_set& e) {
            caught = true;
            if (py::hasattr(e.value(), "code"))
                code = e.value().attr("code").cast<std::string>();
            PyErr_Clear();
        }
        REQUIRE(caught);
        REQUIRE(code == "ui_thread_forbidden");
    }

    // 2. Denied prompt -> raises ToolError(code="tools_not_allowed") and does not call target tool.
    {
        int prompt_count = 0;
        ScopedMessagePromptHook prompt_hook([&](const std::string&) {
            ++prompt_count;
            return false;
        });
        ScopedCallerHook caller_hook(&caller, /*ui_thread=*/false);
        PythonGILState   gil;
        REQUIRE(gil);
        ScopedPluginAuditContext scope(desc.plugin_key);

        py::module_ tools_mod = py::module_::import("orca").attr("host").attr("tools");
        bool        caught    = false;
        std::string code;
        try {
            tools_mod.attr("call")("app_state", py::dict());
        } catch (py::error_already_set& e) {
            caught = true;
            if (py::hasattr(e.value(), "code"))
                code = e.value().attr("code").cast<std::string>();
            PyErr_Clear();
        }
        REQUIRE(caught);
        REQUIRE(code == "tools_not_allowed");
        REQUIRE(prompt_count == 1);
        REQUIRE(caller.last_tool.empty());
    }

    // 3. Approving once persists "tools" permission; second call runs without re-prompting.
    {
        int prompt_count = 0;
        ScopedMessagePromptHook prompt_hook([&](const std::string&) {
            ++prompt_count;
            return true;
        });
        ScopedCallerHook caller_hook(&caller, /*ui_thread=*/false);
        PythonGILState   gil;
        REQUIRE(gil);
        ScopedPluginAuditContext scope(desc.plugin_key);

        py::module_ tools_mod = py::module_::import("orca").attr("host").attr("tools");
        py::dict    res1      = tools_mod.attr("call")("app_state", py::dict()).cast<py::dict>();
        REQUIRE(res1["tool"].cast<std::string>() == "app_state");
        REQUIRE(caller.last_source == "plugin");
        REQUIRE(caller.last_client == desc.plugin_key);
        REQUIRE(prompt_count == 1);

        py::dict res2 = tools_mod.attr("call")("app_state", py::dict()).cast<py::dict>();
        REQUIRE(res2["tool"].cast<std::string>() == "app_state");
        REQUIRE(prompt_count == 1);
    }

    PluginInstallState state;
    REQUIRE(read_install_state(fs::path(desc.plugin_root), state));
    REQUIRE(std::find(state.permissions.tools.begin(), state.permissions.tools.end(), kToolsPermissionTarget) !=
            state.permissions.tools.end());
}

TEST_CASE("orca.register_operation exposes plugin command to NativeCommands and cleans up on unload", "[plugin_mcp]")
{
    McpPluginFixture& fx = shared_fixture();
    const PluginDescriptor desc = fx.install_py_plugin(
        "echo_op_plugin.py",
        "# /// script\n"
        "# requires-python = \">=3.12\"\n"
        "# dependencies = []\n"
        "# [tool.orcaslicer.plugin]\n"
        "# name = \"Echo Op Plugin\"\n"
        "# version = \"0.1.0\"\n"
        "# description = \"Registers custom MCP operation.\"\n"
        "# ///\n"
        "import orca\n"
        "def echo_op(args):\n"
        "    return {\"echoed\": args.get(\"text\", \"\"), \"double\": args.get(\"n\", 0) * 2}\n"
        "class EchoCap(orca.script.ScriptPluginCapabilityBase):\n"
        "    def get_name(self):\n"
        "        return \"EchoCap\"\n"
        "@orca.plugin\n"
        "class Pkg(orca.base):\n"
        "    def register_capabilities(self):\n"
        "        orca.request_permissions(tools=True)\n"
        "        orca.register_capability(EchoCap)\n"
        "        orca.register_operation(\n"
        "            \"echo\",\n"
        "            echo_op,\n"
        "            description=\"Echo input back from plugin\",\n"
        "            read_only=True,\n"
        "        )\n");

    const std::string expected_key = "plugin." + desc.plugin_key + ".echo";

    // Reject load when tools permission prompt is denied.
    {
        int prompts = 0;
        ScopedMessagePromptHook prompt_hook([&](const std::string& msg) {
            ++prompts;
            REQUIRE(msg.find("orca.host.tools") != std::string::npos);
            return false;
        });
        PluginManager::instance().load_plugin(desc.plugin_key, /*skip_deps=*/true);
        std::string wait_err;
        REQUIRE_FALSE(PluginManager::instance().wait_for_plugin_load(desc.plugin_key, std::chrono::seconds(10), wait_err));
        REQUIRE(prompts == 1);
        REQUIRE_FALSE(PluginManager::instance().is_plugin_loaded(desc.plugin_key));
        REQUIRE(GUI::Mcp::NativeCommands::instance().lookup(expected_key) == nullptr);
    }

    // Approve tools permission -> plugin loads and operation is registered & callable via McpCore.
    {
        int prompts = 0;
        ScopedMessagePromptHook prompt_hook([&](const std::string&) {
            ++prompts;
            return true;
        });
        PluginManager::instance().load_plugin(desc.plugin_key, /*skip_deps=*/true);
        std::string wait_err;
        REQUIRE(PluginManager::instance().wait_for_plugin_load(desc.plugin_key, std::chrono::seconds(10), wait_err));
        REQUIRE(prompts == 1);
        REQUIRE(PluginManager::instance().is_plugin_loaded(desc.plugin_key));
    }

    const auto cmd = GUI::Mcp::NativeCommands::instance().lookup(expected_key);
    REQUIRE(cmd != nullptr);
    REQUIRE(cmd->group == "Plugins");
    REQUIRE(cmd->read_only);
    REQUIRE_FALSE(cmd->listed);

    {
        DirectDispatcher dispatcher;
        UiInvoker        invoker(dispatcher);
        JobRegistry      jobs;
        ActivityLog      activity;
        McpCore          core(GUI::Mcp::NativeCommands::instance(), invoker, jobs, &activity);

        const ToolResult r = core.call(expected_key, nlohmann::json{{"text", "hello"}, {"n", 21}}, CallOrigin{"test", "mcp_bridge"});
        REQUIRE_FALSE(r.is_error);
        REQUIRE(r.data["echoed"] == "hello");
        REQUIRE(r.data["double"] == 42);
    }

    // Unload plugin -> operation vanishes immediately from NativeCommands.
    REQUIRE(PluginManager::instance().unload_plugin(desc.plugin_key));
    REQUIRE(GUI::Mcp::NativeCommands::instance().lookup(expected_key) == nullptr);
    REQUIRE_FALSE(PluginOperations::instance().is_plugin_active(desc.plugin_key));
}
