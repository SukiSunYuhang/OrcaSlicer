#pragma once

#include <filesystem>
#include <string>

struct HostScriptResult {
    std::string output;
    std::string error;
};

// Runs one Python file inside the embedded `orca` interpreter.
// The script prints the value under test. On a Python exception, `error` is set
// and `output` is whatever was printed before the exception.
HostScriptResult run_host_script(const std::filesystem::path& script);
