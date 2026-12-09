#include "UiThread.hpp"

#include "slic3r/GUI/GUI_App.hpp"

#include <wx/app.h>
#include <wx/thread.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <future>
#include <memory>
#include <stdexcept>

namespace Slic3r { namespace GUI { namespace Ops {

bool is_app_closing()
{
    return wxTheApp == nullptr || GUI::wxGetApp().is_closing();
}

void run_on_ui_thread(const std::function<void()>& fn, const char* closing_message)
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("The application is not running");
    if (wxIsMainThread()) {
        fn();
        return;
    }
    if (is_app_closing())
        throw std::runtime_error(closing_message);

    struct Call
    {
        enum : int { Pending = 0, Claimed = 1, Abandoned = 2 };
        std::promise<std::exception_ptr> prom;
        std::atomic<int>                 state{Pending};
    };

    auto                            call = std::make_shared<Call>();
    std::future<std::exception_ptr> fut  = call->prom.get_future();

    wxTheApp->CallAfter([call, &fn] {
        int expected = Call::Pending;
        if (!call->state.compare_exchange_strong(expected, Call::Claimed))
            return;
        try {
            fn();
            call->prom.set_value(nullptr);
        } catch (...) {
            call->prom.set_value(std::current_exception());
        }
    });

    while (fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        int expected = Call::Pending;
        if (is_app_closing() && call->state.compare_exchange_strong(expected, Call::Abandoned))
            throw std::runtime_error(closing_message);
    }

    if (std::exception_ptr err = fut.get())
        std::rethrow_exception(err);
}

}}} // namespace Slic3r::GUI::Ops
