#include <catch2/catch_test_macros.hpp>

#include "libslic3r/Utils.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginFsUtils.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"

#include <boost/filesystem.hpp>
#include <pybind11/embed.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace py = pybind11;

namespace {

struct RecordedPrompt {
    std::string              event_name;
    std::vector<std::string> targets;
};

class ScopedPromptHook
{
public:
    explicit ScopedPromptHook(PluginAuditManager::PermissionPrompt prompt)
    {
        PluginAuditManager::set_permission_prompt_for_testing(std::move(prompt));
    }

    ~ScopedPromptHook() { PluginAuditManager::set_permission_prompt_for_testing(nullptr); }

    ScopedPromptHook(const ScopedPromptHook&)            = delete;
    ScopedPromptHook& operator=(const ScopedPromptHook&) = delete;
};

class AuditTestFixture
{
public:
    AuditTestFixture()
    {
        m_previous_data = data_dir();
        m_root          = fs::temp_directory_path() / fs::unique_path("orca-audit-test-%%%%-%%%%-%%%%");
        fs::create_directories(m_root);
        set_data_dir(m_root.string());

        const fs::path source_plugin = m_root / "audit_network_probe.py";
        {
            std::ofstream out(source_plugin.string());
            out << "# /// script\n"
                   "# requires-python = \">=3.12\"\n"
                   "# dependencies = []\n"
                   "# [tool.orcaslicer.plugin]\n"
                   "# name = \"Audit Network Probe\"\n"
                   "# version = \"0.1.0\"\n"
                   "# description = \"Minimal plugin for audit permission tests.\"\n"
                   "# author = \"Snapmaker\"\n"
                   "# ///\n";
        }

        auto& manager = PluginManager::instance();
        try {
            if (!manager.initialize())
                throw std::runtime_error("PluginManager initialization failed");
            std::string error;
            if (!manager.install_plugin(source_plugin, descriptor, error))
                throw std::runtime_error(error);
            manager.discover_plugins();
        } catch (...) {
            manager.shutdown();
            set_data_dir(m_previous_data);
            fs::remove_all(m_root);
            throw;
        }
    }

    ~AuditTestFixture()
    {
        PluginManager::instance().shutdown();
        set_data_dir(m_previous_data);
        fs::remove_all(m_root);
    }

    PluginInstallState load_install_state() const
    {
        PluginInstallState state;
        REQUIRE(read_install_state(fs::path(descriptor.plugin_root), state));
        return state;
    }

    void save_install_state(const PluginInstallState& state) const
    {
        REQUIRE(write_install_state(fs::path(descriptor.plugin_root), state));
    }

    void reset_permissions() const
    {
        PluginInstallState state = load_install_state();
        state.permissions        = {};
        save_install_state(state);
    }

    PluginDescriptor descriptor;

private:
    fs::path    m_root;
    std::string m_previous_data;
};

AuditTestFixture& runtime()
{
    static AuditTestFixture instance;
    return instance;
}

void emit_urllib_request(const std::string& url)
{
    py::module_ sys = py::module_::import("sys");
    sys.attr("audit")("urllib.Request", url, py::none(), py::dict(), "GET");
}

void emit_socket_connect(const std::string& host, int port)
{
    py::module_ sys = py::module_::import("sys");
    sys.attr("audit")("socket.connect", py::none(), py::make_tuple(host, port));
}

} // namespace

TEST_CASE("runtime urllib.Request normalizes http(s) prompts and grants to scheme://host", "[PluginAudit]")
{
    AuditTestFixture& fixture = runtime();
    fixture.reset_permissions();

    std::vector<RecordedPrompt> prompts;
    bool                        allow_prompt = true;
    ScopedPromptHook            prompt_hook([&](const std::string& event_name, const std::vector<std::string>& targets) {
        prompts.push_back({event_name, targets});
        return allow_prompt;
    });

    PythonGILState gil;
    REQUIRE(gil);
    ScopedPluginAuditContext audit_scope(fixture.descriptor.plugin_key);

    SECTION("approving one URL covers sub-paths, queries, ports, and sockets on the same host")
    {
        REQUIRE_NOTHROW(emit_urllib_request("https://API.Example.com:8443/v1/items?page=1#frag"));

        REQUIRE(prompts.size() == 1);
        CHECK(prompts[0].event_name == "urllib.Request");
        CHECK(prompts[0].targets == std::vector<std::string>{"https://api.example.com"});

        const PluginInstallState state = fixture.load_install_state();
        CHECK(state.permissions.network_http == std::vector<std::string>{"https://api.example.com"});

        // Different sub-path, query, and port on the same scheme://host must not re-prompt.
        REQUIRE_NOTHROW(emit_urllib_request("https://api.example.com/v2/other?page=2"));
        REQUIRE_NOTHROW(emit_urllib_request("https://api.example.com:9443/v3/detail"));
        REQUIRE_NOTHROW(emit_socket_connect("api.example.com", 443));
        CHECK(prompts.size() == 1);

        // Different scheme or different host must still prompt for its own scheme://host.
        allow_prompt = false;
        CHECK_THROWS_AS(emit_urllib_request("http://api.example.com/v1/items"), py::error_already_set);
        PluginAuditManager::instance().clear_audit_denial();
        REQUIRE(prompts.size() == 2);
        CHECK(prompts[1].targets == std::vector<std::string>{"http://api.example.com"});

        CHECK_THROWS_AS(emit_urllib_request("https://other.example.com/a/b"), py::error_already_set);
        PluginAuditManager::instance().clear_audit_denial();
        REQUIRE(prompts.size() == 3);
        CHECK(prompts[2].targets == std::vector<std::string>{"https://other.example.com"});
    }

    SECTION("non-http(s) URLs are kept verbatim")
    {
        allow_prompt = false;
        CHECK_THROWS_AS(emit_urllib_request("ftp://files.example.com/pub/archive.zip"), py::error_already_set);
        PluginAuditManager::instance().clear_audit_denial();

        REQUIRE(prompts.size() == 1);
        CHECK(prompts[0].event_name == "urllib.Request");
        CHECK(prompts[0].targets == std::vector<std::string>{"ftp://files.example.com/pub/archive.zip"});
    }

    SECTION("legacy exact-URL grant still matches its own URL and upgrades on another path")
    {
        PluginInstallState state = fixture.load_install_state();
        state.permissions.network_http.push_back("https://legacy.example.com/allowed");
        fixture.save_install_state(state);

        // Exact legacy grant still passes without prompting.
        REQUIRE_NOTHROW(emit_urllib_request("https://legacy.example.com/allowed"));
        CHECK(prompts.empty());

        // Another path on the same host prompts once with scheme://host and then covers future paths.
        REQUIRE_NOTHROW(emit_urllib_request("https://legacy.example.com/other?x=1"));
        REQUIRE(prompts.size() == 1);
        CHECK(prompts[0].targets == std::vector<std::string>{"https://legacy.example.com"});

        REQUIRE_NOTHROW(emit_urllib_request("https://legacy.example.com/third"));
        CHECK(prompts.size() == 1);
    }
}
