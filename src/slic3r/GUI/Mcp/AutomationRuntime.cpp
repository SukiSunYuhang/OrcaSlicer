#include "AutomationRuntime.hpp"

#include "NativeCommands.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Operations/AiPreviewOps.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <wx/thread.h>

namespace Slic3r { namespace GUI { namespace Mcp {

class AutomationRuntime::WxDispatcher final : public Automation::UiDispatcher
{
public:
    explicit WxDispatcher(ModalTracker& modals) : m_modals(modals) {}

    void post(std::function<void()> fn) override
    {
        if (wxTheApp != nullptr && !wxGetApp().is_closing())
            wxGetApp().CallAfter(std::move(fn));
    }

    bool is_ui_thread() const override { return wxIsMainThread(); }

    bool is_closing() const override { return wxTheApp == nullptr || wxGetApp().is_closing(); }

    Automation::GuardState guard_state() const override
    {
        Automation::GuardState gs;
        gs.dialogs    = m_modals.snapshot();
        gs.modal_open = gs.dialogs.is_array() && !gs.dialogs.empty();
        if (gs.modal_open) {
            for (const auto& d : gs.dialogs) {
                if (d.is_object() && d.contains("title") && d["title"].is_string())
                    gs.modal_titles.push_back(d["title"].get<std::string>());
            }
        }
        return gs;
    }

private:
    ModalTracker& m_modals;
};

AutomationRuntime::AutomationRuntime() = default;

AutomationRuntime::~AutomationRuntime()
{
    stop();
    drain(std::chrono::seconds(3));
}

void AutomationRuntime::start()
{
    if (m_started)
        return;
    m_modals     = std::make_unique<ModalTracker>();
    m_dispatcher = std::make_unique<WxDispatcher>(*m_modals);
    m_invoker    = std::make_unique<Automation::UiInvoker>(*m_dispatcher);
    m_core       = std::make_unique<Automation::McpCore>(NativeCommands::instance(), *m_invoker, m_jobs, &m_activity,
                                                       std::chrono::seconds(45), &m_journal);
    m_core->set_mutate_observer([](const std::string& tool, const Automation::CallOrigin& origin) {
        if (origin.source == "ai_preview_internal" ||
            tool == "preview_apply" || tool == "preview_dismiss" || tool == "preview_revert")
            return;
        if (wxTheApp == nullptr || wxGetApp().is_closing())
            return;
        wxGetApp().CallAfter([tool]() {
            if (wxTheApp == nullptr || wxGetApp().is_closing())
                return;
            if (Plater* plater = wxGetApp().plater())
                plater->ai_preview_session().invalidate_if_externally_edited(*plater, tool);
        });
    });
    m_started    = true;
}

void AutomationRuntime::stop()
{
    if (!m_started)
        return;
    if (m_core)
        m_core->shutdown();
}

bool AutomationRuntime::drain(std::chrono::milliseconds timeout)
{
    if (!m_started || !m_core)
        return true;
    return m_core->drain(timeout);
}

int AutomationRuntime::set_session_auto_answer(std::vector<AutoAnswerRule> rules)
{
    std::lock_guard<std::mutex> lock(m_auto_answer_mutex);
    if (!m_modals)
        return 0;
    if (m_session_auto_answer_layer != 0) {
        m_modals->pop_rules(m_session_auto_answer_layer);
        m_session_auto_answer_layer = 0;
    }
    if (!rules.empty())
        m_session_auto_answer_layer = m_modals->push_rules(std::move(rules));
    return m_session_auto_answer_layer;
}

std::vector<std::string> AutomationRuntime::open_modals() const
{
    std::vector<std::string> titles;
    if (!m_modals)
        return titles;
    const nlohmann::json snap = m_modals->snapshot();
    if (snap.is_array()) {
        for (const auto& d : snap) {
            if (d.is_object() && d.contains("title") && d["title"].is_string())
                titles.push_back(d["title"].get<std::string>());
        }
    }
    return titles;
}

}}} // namespace Slic3r::GUI::Mcp
