#include "UiInvoker.hpp"

#include <atomic>
#include <exception>
#include <future>
#include <memory>
#include <utility>

namespace Slic3r { namespace Automation {

namespace {

void check_guard(CommandGuard guard, const GuardState& gs)
{
    if (guard == CommandGuard::Mutate && gs.modal_open) {
        nlohmann::json dialogs = gs.dialogs.is_array() && !gs.dialogs.empty() ? gs.dialogs : nlohmann::json(gs.modal_titles);
        throw ToolFailure("A modal dialog is open; answer it first (dialog_answer)",
                          {{"code", "blocked_by_dialog"}, {"dialogs", std::move(dialogs)}});
    }
}

} // namespace

UiInvoker::UiInvoker(UiDispatcher& dispatcher, std::chrono::milliseconds timeout)
    : m_dispatcher(dispatcher), m_timeout(timeout)
{}

void UiInvoker::shutdown()
{
    m_stopping.store(true);
}

void UiInvoker::run_ui(CommandGuard guard, std::function<void()> fn)
{
    if (m_stopping.load() || m_dispatcher.is_closing())
        throw ToolFailure("Application is shutting down", {{"code", "shutting_down"}});

    if (m_dispatcher.is_ui_thread()) {
        check_guard(guard, m_dispatcher.guard_state());
        fn();
        return;
    }

    struct CallState
    {
        enum : int { Pending = 0, Claimed = 1, Abandoned = 2 };
        std::atomic<int>                 state{Pending};
        std::promise<std::exception_ptr> promise;
    };

    auto state  = std::make_shared<CallState>();
    auto future = state->promise.get_future();

    UiDispatcher* dispatcher = &m_dispatcher;
    m_dispatcher.post([state, guard, dispatcher, fn = std::move(fn)]() mutable {
        int expected = CallState::Pending;
        if (!state->state.compare_exchange_strong(expected, CallState::Claimed))
            return;
        try {
            if (dispatcher->is_closing())
                throw ToolFailure("Application is shutting down", {{"code", "shutting_down"}});
            check_guard(guard, dispatcher->guard_state());
            fn();
            state->promise.set_value(nullptr);
        } catch (...) {
            state->promise.set_value(std::current_exception());
        }
    });

    const auto deadline = std::chrono::steady_clock::now() + m_timeout;
    while (future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (m_stopping.load() || m_dispatcher.is_closing()) {
            int expected = CallState::Pending;
            if (state->state.compare_exchange_strong(expected, CallState::Abandoned))
                throw ToolFailure("Application is shutting down", {{"code", "shutting_down"}});
            // Already claimed on UI thread: wait briefly for completion before returning.
            future.wait_for(std::chrono::seconds(2));
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            int expected = CallState::Pending;
            if (state->state.compare_exchange_strong(expected, CallState::Abandoned))
                throw ToolFailure("UI thread invocation timed out; command did not start", {{"code", "ui_timeout"}});
            // Already running on UI thread; wait for it to finish cleanly.
            future.wait();
            break;
        }
    }

    if (future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        if (std::exception_ptr ex = future.get())
            std::rethrow_exception(ex);
    }
}

void ToolContext::run_ui(CommandGuard guard, std::function<void()> fn) const
{
    ui.run_ui(guard, std::move(fn));
}

}} // namespace Slic3r::Automation
