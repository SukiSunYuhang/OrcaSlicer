#include "McpCore.hpp"

#include "McpArguments.hpp"

#include <exception>
#include <memory>
#include <thread>
#include <utility>

namespace Slic3r { namespace Automation {

McpCore::McpCore(const CommandCatalog& catalog, UiInvoker& ui, JobRegistry& jobs, ActivityLog* activity,
                 std::chrono::milliseconds reply_budget, McpJournal* journal)
    : m_catalog(catalog), m_ui(ui), m_jobs(jobs), m_activity(activity), m_journal(journal), m_reply_budget(reply_budget)
{}

McpCore::~McpCore()
{
    shutdown();
    drain(std::chrono::seconds(3));
}

bool McpCore::enter()
{
    std::lock_guard<std::mutex> lock(m_threads_mutex);
    if (m_stopping)
        return false;
    ++m_active;
    return true;
}

void McpCore::leave()
{
    std::lock_guard<std::mutex> lock(m_threads_mutex);
    if (--m_active <= 0)
        m_threads_cv.notify_all();
}

void McpCore::set_mutate_observer(MutateObserver observer)
{
    std::lock_guard<std::mutex> lock(m_observer_mutex);
    m_mutate_observer = std::move(observer);
}

void McpCore::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(m_threads_mutex);
        m_stopping = true;
    }
    m_ui.shutdown();
    m_jobs.shutdown();
    m_threads_cv.notify_all();
}

bool McpCore::drain(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(m_threads_mutex);
    return m_threads_cv.wait_for(lock, timeout, [&] { return m_active == 0; });
}

void McpCore::log_activity(const CallOrigin& origin, const std::string& tool, const ToolResult& result, std::int64_t duration_ms,
                           const nlohmann::json& args)
{
    const std::string source = origin.source.empty() ? "agent" : origin.source;
    if (m_journal != nullptr)
        m_journal->record(tool, args, source, origin.client, result.is_error, duration_ms, result.message);
    if (m_activity == nullptr)
        return;
    const std::string status = result.is_error ? "error" : "ok";
    m_activity->record(source, origin.client, tool, status, duration_ms, result.is_error ? nlohmann::json(result.message) : args);
}

ToolResult McpCore::call(const std::string& tool, const nlohmann::json& raw_args, const CallOrigin& origin)
{
    if (!enter())
        return ToolResult::error("Snapmaker Orca automation runtime is shutting down", {{"code", "shutting_down"}});

    struct ScopeGuard
    {
        McpCore* core;
        ~ScopeGuard() { core->leave(); }
    } scope{this};

    const auto started = std::chrono::steady_clock::now();
    auto elapsed_ms = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    };

    const std::shared_ptr<const NativeCommand> command = m_catalog.lookup(tool);
    if (command == nullptr) {
        const ToolResult err = ToolResult::error(
            m_catalog.unknown_command(tool, true),
            {{"code", "unknown_tool"}, {"did_you_mean", m_catalog.similar(tool)}});
        log_activity(origin, tool, err, elapsed_ms(), raw_args);
        return err;
    }

    nlohmann::json args = raw_args;
    normalize_arguments(*command, args);
    if (const std::string err_msg = validate_arguments(*command, args); !err_msg.empty()) {
        const ToolResult err = ToolResult::error(err_msg, {{"code", "invalid_arguments"}});
        log_activity(origin, tool, err, elapsed_ms(), args);
        return err;
    }

    if (!command->run) {
        const ToolResult err = ToolResult::error("Tool has no handler registered: " + tool, {{"code", "unimplemented"}});
        log_activity(origin, tool, err, elapsed_ms(), args);
        return err;
    }

    if (command->guard != CommandGuard::Mutate) {
        ToolResult res;
        try {
            ToolContext ctx{m_ui, &m_jobs, {}, nullptr};
            res = command->run(args, ctx);
        } catch (const ToolFailure& ex) {
            res = ToolResult::error(ex.what(), ex.details);
        } catch (const std::exception& ex) {
            res = ToolResult::error(ex.what());
        }
        log_activity(origin, tool, res, elapsed_ms(), args);
        return res;
    }

    bool expected = false;
    if (!m_mutate_busy.compare_exchange_strong(expected, true)) {
        const ToolResult err = ToolResult::error("Another mutation command is already running", {{"code", "busy"}});
        log_activity(origin, tool, err, elapsed_ms(), args);
        return err;
    }

    if (!enter()) {
        m_mutate_busy.store(false);
        return ToolResult::error("Snapmaker Orca automation runtime is shutting down", {{"code", "shutting_down"}});
    }

    std::string job_id;
    try {
        job_id = m_jobs.create(tool);
    } catch (const ToolFailure& ex) {
        m_mutate_busy.store(false);
        leave();
        const ToolResult err = ToolResult::error(ex.what(), ex.details);
        log_activity(origin, tool, err, elapsed_ms(), args);
        return err;
    } catch (const std::exception& ex) {
        m_mutate_busy.store(false);
        leave();
        const ToolResult err = ToolResult::error(ex.what());
        log_activity(origin, tool, err, elapsed_ms(), args);
        return err;
    }

    try {
        std::thread([this, command, args, job_id, origin, started]() {
            ToolResult res;
            try {
                ToolContext ctx{m_ui, &m_jobs, job_id, [this, job_id] { return m_jobs.is_cancelled(job_id); }};
                res = command->run(args, ctx);
                if (m_jobs.is_cancelled(job_id) && !res.is_error)
                    res = ToolResult::error("Cancelled", {{"code", "cancelled"}});
            } catch (const ToolFailure& ex) {
                res = ToolResult::error(ex.what(), ex.details);
            } catch (const std::exception& ex) {
                res = ToolResult::error(ex.what());
            } catch (...) {
                res = ToolResult::error("Unknown error while executing tool");
            }
            const auto dur = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            m_jobs.finish(job_id, res);
            log_activity(origin, command->key, res, dur, args);
            m_mutate_busy.store(false);
            if (!res.is_error) {
                MutateObserver obs;
                {
                    std::lock_guard<std::mutex> lock(m_observer_mutex);
                    obs = m_mutate_observer;
                }
                if (obs) {
                    try {
                        obs(command->key, origin);
                    } catch (...) {
                    }
                }
            }
            leave();
        }).detach();
    } catch (const std::exception& ex) {
        const ToolResult err = ToolResult::error(std::string("Failed to start job thread: ") + ex.what());
        m_jobs.finish(job_id, err);
        m_mutate_busy.store(false);
        leave();
        log_activity(origin, tool, err, elapsed_ms(), args);
        return err;
    }

    const auto rec = m_jobs.wait_for(job_id, m_reply_budget);
    if (rec && rec->status != JobStatus::Working && rec->status != JobStatus::InputRequired)
        return rec->result;

    return ToolResult::ok(
        {{"status", "running"}, {"job", job_id}},
        "Command is still running in the background; poll with app_wait {\"for\":\"job\",\"job\":\"" + job_id + "\"}.");
}

}} // namespace Slic3r::Automation
