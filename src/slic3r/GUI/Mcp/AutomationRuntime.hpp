#pragma once

#include "ModalTracker.hpp"
#include "libslic3r_automation/ActivityLog.hpp"
#include "libslic3r_automation/JobRegistry.hpp"
#include "libslic3r_automation/McpCore.hpp"
#include "libslic3r_automation/McpJournal.hpp"
#include "libslic3r_automation/UiInvoker.hpp"

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

class AutomationRuntime
{
public:
    AutomationRuntime();
    ~AutomationRuntime();

    AutomationRuntime(const AutomationRuntime&)            = delete;
    AutomationRuntime& operator=(const AutomationRuntime&) = delete;

    void start();
    void stop();
    bool drain(std::chrono::milliseconds timeout);

    Automation::McpCore&     core() { return *m_core; }
    Automation::ActivityLog& activity() { return m_activity; }
    Automation::McpJournal&  journal() { return m_journal; }
    Automation::JobRegistry& jobs() { return m_jobs; }
    ModalTracker&            modals() { return *m_modals; }
    const ModalTracker&      modals() const { return *m_modals; }
    int                      set_session_auto_answer(std::vector<AutoAnswerRule> rules);
    std::vector<std::string> open_modals() const;

private:
    class WxDispatcher;

    std::unique_ptr<ModalTracker>           m_modals;
    std::unique_ptr<WxDispatcher>           m_dispatcher;
    Automation::JobRegistry                 m_jobs;
    Automation::ActivityLog                 m_activity;
    Automation::McpJournal                  m_journal;
    std::unique_ptr<Automation::UiInvoker>  m_invoker;
    std::unique_ptr<Automation::McpCore>    m_core;
    std::mutex                              m_auto_answer_mutex;
    int                                     m_session_auto_answer_layer = 0;
    bool                                    m_started = false;
};

}}} // namespace Slic3r::GUI::Mcp
