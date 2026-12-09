#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r { namespace Automation {

struct ActivityEntry
{
    std::uint64_t id          = 0;
    std::string   timestamp;
    std::string   source;
    std::string   client;
    std::string   tool;
    std::string   status;
    std::int64_t  duration_ms = 0;
    std::string   summary;
};

nlohmann::json mask_secrets(const nlohmann::json& value);

class ActivityLog
{
public:
    static constexpr std::size_t kMaxEntries = 500;

    void record(const std::string& source, const std::string& client, const std::string& tool, const std::string& status,
                std::int64_t duration_ms, const nlohmann::json& args_or_summary);

    std::vector<ActivityEntry> entries() const;
    void                       clear();
    void                       set_listener(std::function<void()> listener);

private:
    mutable std::mutex        m_mutex;
    std::deque<ActivityEntry> m_entries;
    std::uint64_t             m_next_id = 1;
    std::function<void()>     m_listener;
};

}} // namespace Slic3r::Automation
