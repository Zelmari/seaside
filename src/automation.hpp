#ifndef SEASIDE_AUTOMATION_HPP
#define SEASIDE_AUTOMATION_HPP

#include "ipc.hpp"
#include "state.hpp"

#include <map>
#include <sys/types.h>

struct wl_client;
struct wl_display;
struct wlr_surface;

namespace seaside {

class Desktop;
class Scene;

// One private Wayland seat per control connection, scoped to an XDG window
// family in a hidden workspace. The display thread owns all operations.
class Automation final {
  public:
    using IsXwayland = std::function<bool(pid_t)>;

    Automation(wl_display *display, Desktop &desktop, Scene &scene, IsXwayland is_xwayland = {});
    ~Automation() noexcept;
    Automation(const Automation &) = delete;
    Automation &operator=(const Automation &) = delete;

    IpcResult request(int owner, std::string_view method, const IpcJson &params);
    void disconnect(int owner) noexcept;
    void projection_changed() noexcept;

  private:
    struct Connection;

    IpcResult open(int owner, WindowId id);
    bool in_use(WindowId family) const;
    wlr_surface *target(const Connection &connection, WindowId id) const noexcept;
    void recheck(Connection &connection) const noexcept;

    wl_display *display_;
    Desktop &desktop_;
    Scene &scene_;
    IsXwayland is_xwayland_;
    std::map<int, std::unique_ptr<Connection>> connections_;
};

} // namespace seaside
#endif
