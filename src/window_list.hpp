#ifndef SEASIDE_WINDOW_LIST_HPP
#define SEASIDE_WINDOW_LIST_HPP

#include "state.hpp"

#include <functional>
#include <memory>

struct wl_display;

namespace seaside {

class Desktop;
struct WindowListState;

// Shows mapped windows to taskbars and docks through
// zwlr_foreign_toplevel_management_v1. Their requests go through Desktop, like
// shortcuts and IPC. Belongs to the display thread. Destroy it before Desktop.
class WindowList final {
  public:
    // Requests are ignored while accepts_requests returns false.
    static std::unique_ptr<WindowList> create(
        wl_display *display, Desktop &desktop,
        std::function<bool()> accepts_requests = [] { return true; }) noexcept;
    ~WindowList() noexcept;
    WindowList(const WindowList &) = delete;
    WindowList &operator=(const WindowList &) = delete;

    // Sends what changed since the last call. Call it after every projection.
    void sync() noexcept;
    // Sends the window's current title and app ID.
    void update_metadata(WindowId id) noexcept;
    // While paused, only windows that close are sent. Resuming sends the rest.
    void set_paused(bool paused) noexcept;

  private:
    explicit WindowList(std::unique_ptr<WindowListState> state) noexcept;
    std::unique_ptr<WindowListState> state_;
};

} // namespace seaside
#endif
