#include "host_script_runner.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <catch2/catch_test_macros.hpp>

namespace {

std::filesystem::path host_script_root()
{
    return std::filesystem::path(HOST_SCRIPT_DIR);
}

bool is_python_script(const std::filesystem::directory_entry& entry)
{
    return entry.is_regular_file()
        && entry.path().extension() == ".py"
        && entry.path().filename().string().rfind('_', 0) != 0;
}

} // namespace

TEST_CASE("each host binding script runs", "[HostApi]")
{
    const std::filesystem::path hosts = host_script_root() / "hosts";
    int ran = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(hosts)) {
        if (!is_python_script(entry))
            continue;
        const HostScriptResult result = run_host_script(entry.path());
        INFO(entry.path().filename().string());
        INFO(result.output);
        INFO(result.error);
        REQUIRE(result.error.empty());
        ++ran;
    }
    REQUIRE(ran > 0);

    const std::filesystem::path gui = hosts / "gui";
    int listed = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(gui)) {
        if (!is_python_script(entry))
            continue;
        std::ifstream input(entry.path());
        std::string first;
        std::getline(input, first);
        const std::string rest((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        INFO(entry.path().filename().string());
        REQUIRE(first == "# needs: gui");
        REQUIRE(rest.find("orca.host") != std::string::npos);
        ++listed;
    }
    REQUIRE(listed > 0);
}
