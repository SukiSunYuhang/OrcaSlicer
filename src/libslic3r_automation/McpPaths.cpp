#include "McpPaths.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <exception>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Slic3r { namespace Automation {

namespace fs = boost::filesystem;

std::string mcp_dir(const std::string& data_dir)
{
    if (data_dir.empty())
        return {};
    return (fs::path(data_dir) / "mcp").string();
}

std::string token_file_path(const std::string& data_dir)
{
    const std::string dir = mcp_dir(data_dir);
    if (dir.empty())
        return {};
    return (fs::path(dir) / "token").string();
}

std::string discovery_file_path(const std::string& data_dir)
{
    const std::string dir = mcp_dir(data_dir);
    if (dir.empty())
        return {};
    return (fs::path(dir) / "server.json").string();
}

bool write_discovery_file(const std::string& data_dir, int port, std::uint64_t pid, const std::string& url,
                          const std::string& token_file, const std::string& version, std::string& err)
{
    const std::string dir  = mcp_dir(data_dir);
    const std::string path = discovery_file_path(data_dir);
    if (dir.empty() || path.empty()) {
        err = "data_dir is empty";
        return false;
    }

    const std::string tmp = path + "." + std::to_string(pid) + ".tmp";
    try {
        fs::create_directories(fs::path(dir));
        const nlohmann::json j{
            {"port", port},
            {"pid", pid},
            {"url", url},
            {"token_file", token_file},
            {"version", version},
        };
        const std::string payload = j.dump(2) + '\n';

        {
            boost::nowide::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                err = "failed to open " + tmp;
                return false;
            }
            ofs << payload;
            ofs.flush();
            if (!ofs) {
                err = "failed to write " + tmp;
                return false;
            }
        }

#ifdef _WIN32
        const std::wstring wtmp  = boost::nowide::widen(tmp);
        const std::wstring wpath = boost::nowide::widen(path);
        DWORD              last_err = 0;
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (::MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return true;
            last_err = ::GetLastError();
            if (last_err != ERROR_SHARING_VIOLATION && last_err != ERROR_ACCESS_DENIED)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        boost::system::error_code rm_ec;
        fs::remove(fs::path(tmp), rm_ec);

        // Fallback if atomic rename is temporarily blocked by AV/file-watcher handles:
        // write directly into the target file so clients and watchers can still read server.json.
        for (int attempt = 0; attempt < 5; ++attempt) {
            boost::nowide::ofstream direct(path, std::ios::binary | std::ios::trunc);
            if (direct) {
                direct << payload;
                direct.flush();
                if (direct)
                    return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        err = "MoveFileExW(" + tmp + " -> " + path + ") failed with Win32 error " + std::to_string(last_err)
              + ", and direct overwrite fallback also failed";
        return false;
#else
        fs::rename(fs::path(tmp), fs::path(path));
        return true;
#endif
    } catch (const std::exception& ex) {
        boost::system::error_code rm_ec;
        fs::remove(fs::path(tmp), rm_ec);
        err = ex.what();
        return false;
    }
}

void remove_discovery_file(const std::string& data_dir, std::uint64_t expected_pid, bool force)
{
    const std::string path = discovery_file_path(data_dir);
    if (path.empty())
        return;
    try {
        if (!fs::exists(fs::path(path)))
            return;
        if (!force && expected_pid != 0) {
            if (auto info = read_discovery_file(data_dir); info && info->pid != 0 && info->pid != expected_pid)
                return;
        }
        boost::system::error_code ec;
        fs::remove(fs::path(path), ec);
    } catch (const std::exception&) {}
}

std::optional<DiscoveryInfo> read_discovery_file(const std::string& data_dir)
{
    const std::string path = discovery_file_path(data_dir);
    if (path.empty())
        return std::nullopt;
    try {
        boost::nowide::ifstream ifs(path, std::ios::binary);
        if (!ifs)
            return std::nullopt;
        const nlohmann::json j = nlohmann::json::parse(ifs, nullptr, false);
        if (j.is_discarded() || !j.is_object())
            return std::nullopt;
        DiscoveryInfo info;
        info.port       = j.value("port", 0);
        info.pid        = j.value("pid", std::uint64_t{0});
        info.url        = j.value("url", std::string{});
        info.token_file = j.value("token_file", std::string{});
        info.version    = j.value("version", std::string{});
        if (info.port <= 0 || info.port > 65535)
            return std::nullopt;
        return info;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}} // namespace Slic3r::Automation
