#include "McpJournal.hpp"

#include "ActivityLog.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace Slic3r { namespace Automation {

void McpJournal::record(const std::string& tool, const nlohmann::json& arguments, const std::string& source, const std::string& client,
                        bool is_error, std::int64_t duration_ms, const std::string& error_message)
{
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    JournalEntry e;
    e.timestamp_ms = now_ms;
    e.tool         = tool;
    e.arguments    = arguments.is_object() ? mask_secrets(arguments) : nlohmann::json::object();
    e.source       = source;
    e.client       = client;
    e.is_error     = is_error;
    e.duration_ms  = duration_ms;
    if (is_error)
        e.error_message = error_message;

    std::lock_guard<std::mutex> lock(m_mutex);
    e.seq = m_next_seq++;
    m_entries.push_back(std::move(e));
    while (m_entries.size() > kMaxEntries)
        m_entries.pop_front();
}

std::vector<JournalEntry> McpJournal::entries(std::size_t limit) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (limit == 0 || limit >= m_entries.size())
        return {m_entries.begin(), m_entries.end()};
    const auto start = m_entries.end() - static_cast<std::ptrdiff_t>(limit);
    return {start, m_entries.end()};
}

nlohmann::json McpJournal::entries_json(std::size_t limit) const
{
    const auto     list = entries(limit);
    nlohmann::json out  = nlohmann::json::array();
    for (const JournalEntry& e : list) {
        nlohmann::json item{
            {"seq", e.seq},
            {"timestamp_ms", e.timestamp_ms},
            {"tool", e.tool},
            {"args", e.arguments},
            {"source", e.source},
            {"client", e.client},
            {"is_error", e.is_error},
            {"duration_ms", e.duration_ms},
        };
        if (!e.error_message.empty())
            item["error"] = e.error_message;
        out.push_back(std::move(item));
    }
    return out;
}

nlohmann::json McpJournal::export_replay_json(std::size_t limit) const
{
    const auto     list  = entries(limit);
    nlohmann::json steps = nlohmann::json::array();
    for (const JournalEntry& e : list) {
        nlohmann::json step{
            {"tool", e.tool},
            {"args", e.arguments},
        };
        if (e.is_error)
            step["expect_error"] = true;
        steps.push_back(std::move(step));
    }
    return nlohmann::json{
        {"version", 1},
        {"stop_on_error", true},
        {"steps", std::move(steps)},
    };
}

void McpJournal::clear()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_entries.clear();
}

std::size_t McpJournal::size() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_entries.size();
}

}} // namespace Slic3r::Automation
