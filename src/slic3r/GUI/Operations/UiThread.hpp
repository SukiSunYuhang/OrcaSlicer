#pragma once

#include <functional>

namespace Slic3r { namespace GUI { namespace Ops {

bool is_app_closing();

// Execute `fn` synchronously on the wx UI thread.
// Throws std::runtime_error if wxTheApp is null or shutting down, and preserves
// any C++ exception thrown by `fn` across thread boundaries.
void run_on_ui_thread(const std::function<void()>& fn, const char* closing_message = "The application is closing");

}}} // namespace Slic3r::GUI::Ops
