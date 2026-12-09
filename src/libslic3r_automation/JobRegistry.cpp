#include "JobRegistry.hpp"

#include <utility>

namespace Slic3r { namespace Automation {

const char* job_status_name(JobStatus status)
{
    switch (status) {
    case JobStatus::Working: return "working";
    case JobStatus::InputRequired: return "input_required";
    case JobStatus::Completed: return "completed";
    case JobStatus::Failed: return "failed";
    case JobStatus::Cancelled: return "cancelled";
    }
    return "working";
}

std::string JobRegistry::create(const std::string& tool, std::function<void()> on_cancel)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping)
        throw ToolFailure("Application is shutting down", {{"code", "shutting_down"}});
    if (m_running.size() >= kMaxRunning)
        throw ToolFailure("Too many background jobs running", {{"code", "too_many_jobs"}});

    const std::string id = "job-" + std::to_string(m_next_id++);
    Entry             entry;
    entry.record.id         = id;
    entry.record.tool       = tool;
    entry.record.status     = JobStatus::Working;
    entry.record.created_at = std::chrono::steady_clock::now();
    entry.on_cancel         = std::move(on_cancel);
    m_running.emplace(id, std::move(entry));
    m_cv.notify_all();
    return id;
}

void JobRegistry::finish(const std::string& id, ToolResult result)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto                  it = m_running.find(id);
    if (it == m_running.end())
        return;
    JobRecord rec  = std::move(it->second.record);
    rec.finished_at = std::chrono::steady_clock::now();
    if (rec.cancel_requested)
        rec.status = JobStatus::Cancelled;
    else
        rec.status = result.is_error ? JobStatus::Failed : JobStatus::Completed;
    rec.result = std::move(result);
    m_running.erase(it);

    m_finished.push_back(std::move(rec));
    while (m_finished.size() > kKeepFinished)
        m_finished.pop_front();
    m_cv.notify_all();
}

bool JobRegistry::cancel(const std::string& id)
{
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto                  it = m_running.find(id);
        if (it == m_running.end())
            return false;
        it->second.record.cancel_requested = true;
        cb                                 = it->second.on_cancel;
    }
    if (cb)
        cb();
    m_cv.notify_all();
    return true;
}

bool JobRegistry::is_cancelled(const std::string& id) const
{
    if (id.empty())
        return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping)
        return true;
    const auto it = m_running.find(id);
    return it != m_running.end() && it->second.record.cancel_requested;
}

std::optional<JobRecord> JobRegistry::get(const std::string& id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (const auto it = m_running.find(id); it != m_running.end())
        return it->second.record;
    for (auto it = m_finished.rbegin(); it != m_finished.rend(); ++it) {
        if (it->id == id)
            return *it;
    }
    return std::nullopt;
}

std::optional<JobRecord> JobRegistry::wait_for(const std::string& id, std::chrono::milliseconds timeout) const
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto                   deadline = std::chrono::steady_clock::now() + timeout;
    auto                         find_finished = [&]() -> std::optional<JobRecord> {
        for (auto it = m_finished.rbegin(); it != m_finished.rend(); ++it) {
            if (it->id == id)
                return *it;
        }
        return std::nullopt;
    };

    while (true) {
        if (auto done = find_finished())
            return done;
        const auto it = m_running.find(id);
        if (it == m_running.end())
            return std::nullopt;
        if (m_stopping)
            return it->second.record;
        if (m_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
            if (auto done = find_finished())
                return done;
            if (const auto cur = m_running.find(id); cur != m_running.end())
                return cur->second.record;
            return std::nullopt;
        }
    }
}

std::size_t JobRegistry::running_count() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_running.size();
}

void JobRegistry::shutdown()
{
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
        for (auto& [_, entry] : m_running) {
            entry.record.cancel_requested = true;
            if (entry.on_cancel)
                cbs.push_back(entry.on_cancel);
        }
    }
    for (const auto& cb : cbs)
        cb();
    m_cv.notify_all();
}

bool ToolContext::is_cancelled() const
{
    if (cancelled && cancelled())
        return true;
    return jobs != nullptr && !job_id.empty() && jobs->is_cancelled(job_id);
}

}} // namespace Slic3r::Automation
