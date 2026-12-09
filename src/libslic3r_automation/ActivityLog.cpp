#include "ActivityLog.hpp"

#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <utility>

namespace Slic3r { namespace Automation {

namespace {

std::string to_lower_copy(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool is_secret_key(const std::string& key)
{
    const std::string low = to_lower_copy(key);
    return low.find("token") != std::string::npos || low.find("password") != std::string::npos ||
           low.find("secret") != std::string::npos || low.find("api_key") != std::string::npos ||
           low.find("apikey") != std::string::npos || low.find("authorization") != std::string::npos;
}

std::string current_timestamp_hms()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
#ifdef _WIN32
    localtime_s(&tm_val, &tt);
#else
    localtime_r(&tt, &tm_val);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_val, "%H:%M:%S");
    return oss.str();
}

} // namespace

nlohmann::json mask_secrets(const nlohmann::json& value)
{
    if (value.is_object()) {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [k, v] : value.items()) {
            if (is_secret_key(k))
                out[k] = "***";
            else
                out[k] = mask_secrets(v);
        }
        return out;
    }
    if (value.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : value)
            out.push_back(mask_secrets(item));
        return out;
    }
    return value;
}

void ActivityLog::record(const std::string& source, const std::string& client, const std::string& tool, const std::string& status,
                         std::int64_t duration_ms, const nlohmann::json& args_or_summary)
{
    std::function<void()> listener;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ActivityEntry entry;
        entry.id          = m_next_id++;
        entry.timestamp   = current_timestamp_hms();
        entry.source      = source;
        entry.client      = client;
        entry.tool        = tool;
        entry.status      = status;
        entry.duration_ms = duration_ms;
        if (args_or_summary.is_string()) {
            entry.summary = args_or_summary.get<std::string>();
        } else {
            std::string dumped = mask_secrets(args_or_summary).dump();
            if (dumped.size() > 240)
                dumped = dumped.substr(0, 237) + "...";
            entry.summary = std::move(dumped);
        }
        m_entries.push_back(std::move(entry));
        while (m_entries.size() > kMaxEntries)
            m_entries.pop_front();
        listener = m_listener;
    }
    if (listener)
        listener();
}

std::vector<ActivityEntry> ActivityLog::entries() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return {m_entries.begin(), m_entries.end()};
}

void ActivityLog::clear()
{
    std::function<void()> listener;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_entries.clear();
        listener = m_listener;
    }
    if (listener)
        listener();
}

void ActivityLog::set_listener(std::function<void()> listener)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_listener = std::move(listener);
}

}} // namespace Slic3r::Automation
