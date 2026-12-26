#ifndef SEASIDE_AUTOMATION_HPP
#define SEASIDE_AUTOMATION_HPP

#include "ipc.hpp"
#include "state.hpp"

#include <map>
#include <sys/types.h>
#include <wayland-server-core.h>

struct wl_client;
struct wl_display;
struct wlr_seat;
struct wlr_surface;

namespace seaside {

class Desktop;
class Scene;
class TtyInput;

// One private Wayland seat per control connection, scoped to an XDG window
// family in a hidden workspace. X11 windows share one Wayland client, the
// bridge, which gives the seat its own pointer and focus inside Xwayland and
// binds the keyboard only once it has. The display thread owns all operations.
class Automation final {
  public:
    using IsXwayland = std::function<bool(pid_t)>;

    Automation(wl_display *display, Desktop &desktop, Scene &scene, IsXwayland is_xwayland = {},
               const TtyInput *input = nullptr);
    ~Automation() noexcept;
    Automation(const Automation &) = delete;
    Automation &operator=(const Automation &) = delete;

    IpcResult request(int owner, std::string_view method, const IpcJson &params);
    void disconnect(int owner) noexcept;
    void projection_changed() noexcept;
    // Lets go of every key and button that automation holds.
    void release_all() noexcept;

  private:
    struct Connection;
    struct SeatListener {
        wl_listener listener;
        Automation *owner;
    };

    IpcResult open(int owner, WindowId id);
    bool in_use(WindowId family, const wl_client *client, bool x11) const;
    wlr_surface *target(const Connection &connection, WindowId id) const noexcept;
    void recheck(Connection &connection) const noexcept;
    void unwatch_physical_seat() noexcept;
    static void on_physical_focus(wl_listener *listener, void *) noexcept;
    static void on_physical_seat_destroy(wl_listener *listener, void *) noexcept;

    wl_display *display_;
    Desktop &desktop_;
    Scene &scene_;
    const TtyInput *input_;
    wlr_seat *physical_seat_;
    std::uint64_t x11_seats_ = 0;
    IsXwayland is_xwayland_;
    SeatListener physical_pointer_, physical_keyboard_, physical_destroy_;
    std::map<int, std::unique_ptr<Connection>> connections_;
};

} // namespace seaside
#endif
