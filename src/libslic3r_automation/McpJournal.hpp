#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r { namespace Automation {

struct JournalEntry
{
    std::uint64_t  seq         = 0;
    std::int64_t   timestamp_ms = 0;
    std::string    tool;
    nlohmann::json arguments   = nlohmann::json::object();
    std::string    source;
    std::string    client;
    bool           is_error    = false;
    std::int64_t   duration_ms = 0;
    std::string    error_message;
};

class McpJournal
{
public:
    static constexpr std::size_t kMaxEntries = 500;

    void record(const std::string& tool, const nlohmann::json& arguments, const std::string& source, const std::string& client,
                bool is_error, std::int64_t duration_ms, const std::string& error_message = {});

    std::vector<JournalEntry> entries(std::size_t limit = 0) const;
    nlohmann::json            entries_json(std::size_t limit = 0) const;
    nlohmann::json            export_replay_json(std::size_t limit = 0) const;
    void                      clear();
    std::size_t               size() const;

private:
    mutable std::mutex       m_mutex;
    std::deque<JournalEntry> m_entries;
    std::uint64_t            m_next_seq = 1;
};

}} // namespace Slic3r::Automation
