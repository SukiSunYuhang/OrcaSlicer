#pragma once

#include "ActivityLog.hpp"
#include "CommandCatalog.hpp"
#include "CommandTypes.hpp"
#include "JobRegistry.hpp"
#include "McpJournal.hpp"
#include "UiInvoker.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>

namespace Slic3r { namespace Automation {

class McpCore : public ToolCaller
{
public:
    using MutateObserver = std::function<void(const std::string& tool, const CallOrigin& origin)>;

    McpCore(const CommandCatalog& catalog, UiInvoker& ui, JobRegistry& jobs, ActivityLog* activity = nullptr,
            std::chrono::milliseconds reply_budget = std::chrono::seconds(45), McpJournal* journal = nullptr);
    ~McpCore() override;

    ToolResult call(const std::string& tool, const nlohmann::json& args, const CallOrigin& origin) override;

    void set_mutate_observer(MutateObserver observer);

    void shutdown();
    bool drain(std::chrono::milliseconds timeout);

    const CommandCatalog& catalog() const { return m_catalog; }
    UiInvoker&            ui() { return m_ui; }
    JobRegistry&          jobs() { return m_jobs; }
    ActivityLog*          activity() { return m_activity; }
    McpJournal*           journal() { return m_journal; }
    void                  set_journal(McpJournal* journal) { m_journal = journal; }

private:
    bool enter();
    void leave();
    void log_activity(const CallOrigin& origin, const std::string& tool, const ToolResult& result, std::int64_t duration_ms,
                      const nlohmann::json& args);

    const CommandCatalog&     m_catalog;
    UiInvoker&                m_ui;
    JobRegistry&              m_jobs;
    ActivityLog*              m_activity;
    McpJournal*               m_journal;
    std::chrono::milliseconds m_reply_budget;

    std::atomic<bool>       m_mutate_busy{false};
    std::mutex              m_observer_mutex;
    MutateObserver          m_mutate_observer;
    std::mutex              m_threads_mutex;
    std::condition_variable m_threads_cv;
    int                     m_active   = 0;
    bool                    m_stopping = false;
};

}} // namespace Slic3r::Automation
