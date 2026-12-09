#include "McpToken.hpp"

#include "McpPaths.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <array>
#include <cctype>
#include <cstdint>
#include <exception>
#include <fstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Slic3r { namespace Automation {

namespace fs = boost::filesystem;

namespace {

std::string trim_ws(std::string s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
    std::size_t first = 0;
    while (first < s.size() && std::isspace(static_cast<unsigned char>(s[first])))
        ++first;
    if (first > 0)
        s.erase(0, first);
    return s;
}

bool random_bytes(unsigned char* out, std::size_t len)
{
#ifdef _WIN32
    return BCryptGenRandom(nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    const int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return false;
    std::size_t total = 0;
    while (total < len) {
        const ssize_t n = ::read(fd, out + total, len - total);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        total += static_cast<std::size_t>(n);
    }
    ::close(fd);
    return true;
#endif
}

std::string to_hex(const unsigned char* data, std::size_t len)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out;
    out.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

bool restrict_owner_only(const std::string& path, std::string& err)
{
#ifdef _WIN32
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        err = "OpenProcessToken failed";
        return false;
    }
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(token);
        err = "GetTokenInformation size query failed";
        return false;
    }
    std::vector<unsigned char> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        CloseHandle(token);
        err = "GetTokenInformation failed";
        return false;
    }
    CloseHandle(token);

    PSID user_sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_READ | GENERIC_WRITE | DELETE;
    ea.grfAccessMode        = SET_ACCESS;
    ea.grfInheritance       = NO_INHERITANCE;
    ea.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType  = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName    = reinterpret_cast<LPWSTR>(user_sid);

    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &ea, nullptr, &acl) != ERROR_SUCCESS) {
        err = "SetEntriesInAclW failed";
        return false;
    }
    std::wstring wpath = boost::nowide::widen(path);
    const DWORD  rc    = SetNamedSecurityInfoW(
        wpath.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    LocalFree(acl);
    if (rc != ERROR_SUCCESS) {
        err = "SetNamedSecurityInfoW failed";
        return false;
    }
    return true;
#else
    if (::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0) {
        err = "chmod 0600 failed";
        return false;
    }
    return true;
#endif
}

std::string write_new_token(const std::string& data_dir, std::string& err)
{
    const std::string dir  = mcp_dir(data_dir);
    const std::string path = token_file_path(data_dir);
    if (dir.empty() || path.empty()) {
        err = "data_dir is empty";
        return {};
    }

    std::array<unsigned char, 32> bytes{};
    if (!random_bytes(bytes.data(), bytes.size())) {
        err = "failed to generate random token bytes";
        return {};
    }
    const std::string token = to_hex(bytes.data(), bytes.size());

    try {
        fs::create_directories(fs::path(dir));
        {
            boost::nowide::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                err = "failed to open " + path;
                return {};
            }
            ofs << token << '\n';
            ofs.flush();
            if (!ofs) {
                err = "failed to write " + path;
                return {};
            }
        }
        if (!restrict_owner_only(path, err))
            return {};
        return token;
    } catch (const std::exception& ex) {
        err = ex.what();
        return {};
    }
}

} // namespace

std::string read_token_file(const std::string& token_path)
{
    if (token_path.empty())
        return {};
    try {
        boost::nowide::ifstream ifs(token_path, std::ios::binary);
        if (!ifs)
            return {};
        std::string line;
        std::getline(ifs, line);
        return trim_ws(std::move(line));
    } catch (const std::exception&) {
        return {};
    }
}

std::string load_or_create_token(const std::string& data_dir, std::string& err)
{
    const std::string path = token_file_path(data_dir);
    if (path.empty()) {
        err = "data_dir is empty";
        return {};
    }
    const std::string existing = read_token_file(path);
    if (!existing.empty())
        return existing;
    return write_new_token(data_dir, err);
}

std::string regenerate_token(const std::string& data_dir, std::string& err)
{
    return write_new_token(data_dir, err);
}

bool constant_time_equals(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

}} // namespace Slic3r::Automation
