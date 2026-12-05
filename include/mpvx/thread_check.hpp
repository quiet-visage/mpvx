#pragma once

// Debug-only thread-affinity guardrail (docs/playlists-queue-spec.md §7.1: the queue, the End
// HUD controller and the playlist picker model are GUI-thread only, with no locks).
//
// main() and the UI test harnesses call mark_gui_thread() on the thread that runs the Slint
// event loop. MPVX_ASSERT_GUI_THREAD() then aborts if code meant for that thread runs anywhere
// else. It does nothing in NDEBUG builds, and nothing until a GUI thread has been marked, so
// pure unit tests of these classes need no setup.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace mpvx {

namespace detail {
inline std::atomic<std::thread::id>& gui_thread_id() noexcept {
    static std::atomic<std::thread::id> id{};
    return id;
}
} // namespace detail

inline void mark_gui_thread() noexcept { detail::gui_thread_id().store(std::this_thread::get_id()); }

// True when no GUI thread is marked, or when called on it.
[[nodiscard]] inline bool on_gui_thread_or_unmarked() noexcept {
    const std::thread::id marked = detail::gui_thread_id().load();
    return marked == std::thread::id{} || marked == std::this_thread::get_id();
}

} // namespace mpvx

#ifdef NDEBUG
#define MPVX_ASSERT_GUI_THREAD() ((void)0)
#else
#define MPVX_ASSERT_GUI_THREAD()                                                                   \
    do {                                                                                           \
        if (!::mpvx::on_gui_thread_or_unmarked()) {                                                \
            std::fprintf(stderr, "[mpvx] %s:%d: %s called off the GUI thread\n", __FILE__,         \
                         __LINE__, __func__);                                                      \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)
#endif
