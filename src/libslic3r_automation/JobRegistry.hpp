#pragma once

#include "CommandTypes.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace Slic3r { namespace Automation {

enum class JobStatus
{
    Working,
    InputRequired,
    Completed,
    Failed,
    Cancelled
};

struct JobRecord
{
    std::string                           id;
    std::string                           tool;
    JobStatus                             status = JobStatus::Working;
    ToolResult                            result;
    std::chrono::steady_clock::time_point created_at;
    std::chrono::steady_clock::time_point finished_at;
    bool                                  cancel_requested = false;
};

class JobRegistry
{
public:
    static constexpr std::size_t kMaxRunning   = 64;
    static constexpr std::size_t kKeepFinished = 64;

    std::string              create(const std::string& tool, std::function<void()> on_cancel = {});
    void                     finish(const std::string& id, ToolResult result);
    bool                     cancel(const std::string& id);
    bool                     is_cancelled(const std::string& id) const;
    std::optional<JobRecord> get(const std::string& id) const;
    std::optional<JobRecord> wait_for(const std::string& id, std::chrono::milliseconds timeout) const;
    std::size_t              running_count() const;
    void                     shutdown();

private:
    struct Entry
    {
        JobRecord             record;
        std::function<void()> on_cancel;
    };

    mutable std::mutex              m_mutex;
    mutable std::condition_variable m_cv;
    std::uint64_t                   m_next_id = 1;
    std::map<std::string, Entry>    m_running;
    std::deque<JobRecord>           m_finished;
    bool                            m_stopping = false;
};

const char* job_status_name(JobStatus status);

}} // namespace Slic3r::Automation
