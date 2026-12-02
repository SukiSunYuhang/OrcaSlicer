#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "libslic3r/Utils.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginFsUtils.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/filesystem.hpp>
#include <pybind11/embed.h>

#include <algorithm>
#include <clocale>
#include <fstream>
#include <locale>
#include <stdexcept>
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

namespace {

// Converts paths as UTF-8 for the test's lifetime, matching app startup.
struct Utf8PathConversion
{
    std::locale previous = boost::nowide::nowide_filesystem();
    ~Utf8PathConversion() { fs::path::imbue(previous); }
};

// Switches the C library's character classification to a single-byte code page,
// as Windows UI languages (e.g. Russian_Russia.1251) do when available.
struct SingleByteCtypeLocale
{
    std::string previous;
    bool        applied = false;

    SingleByteCtypeLocale()
    {
        if (const char* current = std::setlocale(LC_CTYPE, nullptr))
            previous = current;
        applied = std::setlocale(LC_CTYPE, ".1251") != nullptr;
    }
    ~SingleByteCtypeLocale()
    {
        if (applied)
            std::setlocale(LC_CTYPE, previous.c_str());
    }
};

struct TempDirGuard
{
    fs::path path = fs::temp_directory_path() / fs::unique_path("orca-pep723-test-%%%%-%%%%-%%%%");
    TempDirGuard() { fs::create_directories(path); }
    ~TempDirGuard()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

TEST_CASE("Plugin audit keyword check keeps non-Latin path names intact", "[PluginAudit]")
{
    runtime();
    const PluginAuditManager& mgr = PluginAuditManager::instance();

    const Utf8PathConversion    utf8_paths;
    const SingleByteCtypeLocale ctype;
    INFO("single-byte C locale in use: " << (ctype.applied ? "yes" : "no"));

    const std::string folder   = "\xD0\x9D\xD0\xBE\xD0\xB2\xD0\xB0\xD1\x8F \xD0\xBF\xD0\xB0\xD0\xBF\xD0\xBA\xD0\xB0";
    const std::string part     = "\xD0\xB4\xD0\xB5\xD1\x82\xD0\xB0\xD0\xBB\xD1\x8C.stl";
    const std::string settings = "\xD0\xBD\xD0\xB0\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD0\xBA\xD0\xB8.INI";

    SECTION("a path with non-Latin names is checked without an error and allowed")
    {
        bool denied = true;
        CHECK_NOTHROW(denied = mgr.is_denied_path_keyword(fs::path("/models/" + folder + "/" + part)));
        CHECK_FALSE(denied);
    }

    SECTION("keywords and config files next to non-Latin names are still denied, in any case")
    {
        CHECK(mgr.is_denied_path_keyword(fs::path("/models/" + folder + "/CONFIG/a.stl")));
        CHECK(mgr.is_denied_path_keyword(fs::path("/models/" + folder + "/" + settings)));
    }
}

TEST_CASE("A permission prompt that throws denies the event", "[PluginAudit]")
{
    AuditTestFixture& fixture = runtime();
    fixture.reset_permissions();

    std::vector<RecordedPrompt> prompts;
    ScopedPromptHook            prompt_hook([&](const std::string& event_name, const std::vector<std::string>& targets) -> bool {
        prompts.push_back({event_name, targets});
        throw std::runtime_error("prompt failed");
    });

    PythonGILState gil;
    REQUIRE(gil);
    ScopedPluginAuditContext audit_scope(fixture.descriptor.plugin_key);

    CHECK_THROWS_AS(emit_urllib_request("https://prompt-throw.example.com/v1"), py::error_already_set);
    PluginAuditManager::instance().clear_audit_denial();
    REQUIRE(prompts.size() == 1);
    CHECK(prompts[0].event_name == "urllib.Request");
    CHECK(prompts[0].targets == std::vector<std::string>{"https://prompt-throw.example.com"});
}

TEST_CASE("a .py plugin's PEP 723 dependencies split only at the commas between items", "[PluginAudit][PluginFsUtils]")
{
    const std::string array = GENERATE(std::string("[\"numpy>=1.20,<2\", 'pillow']\n"),
                                       std::string("[\n#   \"numpy>=1.20,<2\",\n#   \"pillow\",\n# ]\n"),
                                       std::string("[\n#   \"numpy>=1.20,<2\", \"pillow\",\n# ]\n"),
                                       std::string("[\"numpy>=1.20,<2\",\n#   \"pillow\",\n# ]\n"),
                                       std::string("[  # runtime, pinned\n"
                                                   "#   \"numpy>=1.20,<2\",  # below 2, for now\n"
                                                   "#   'pillow']\n"));
    TempDirGuard  dir;
    const fs::path py = dir.path / "deps.py";
    {
        std::ofstream out(py.string());
        out << "# /// script\n# dependencies = " << array
            << "#\n# [tool.orcaslicer.plugin]\n# name = \"Deps\"\n# ///\nprint('ok')\n";
    }

    PluginDescriptor descriptor;
    std::string      error;
    REQUIRE(read_python_plugin_metadata(py, descriptor, error));
    INFO(array);
    CHECK(descriptor.dependencies == std::vector<std::string>{"numpy>=1.20,<2", "pillow"});
    CHECK(descriptor.name == "Deps");
}

TEST_CASE("an unclosed PEP 723 dependencies array fails cleanly", "[PluginAudit][PluginFsUtils]")
{
    TempDirGuard   dir;
    const fs::path py = dir.path / "unclosed.py";
    {
        std::ofstream out(py.string());
        out << "# /// script\n# dependencies = [\"numpy>=1.20,<2\"\n# ///\nprint('ok')\n";
    }

    PluginDescriptor descriptor;
    std::string      error;
    CHECK_FALSE(read_python_plugin_metadata(py, descriptor, error));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("unclosed"));
}

TEST_CASE("Bundled Python trusts system CA certificates", "[PluginAudit]")
{
    runtime();
    PythonGILState gil;
    REQUIRE(gil);

    const py::module_ ssl   = py::module_::import("ssl");
    const py::dict    stats = ssl.attr("create_default_context")().attr("cert_store_stats")().cast<py::dict>();
    CHECK(stats["x509_ca"].cast<int>() > 0);
}
