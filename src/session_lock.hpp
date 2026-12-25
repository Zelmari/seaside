#ifndef SEASIDE_SESSION_LOCK_HPP
#define SEASIDE_SESSION_LOCK_HPP

#include <functional>
#include <memory>
#include <utility>

struct wl_display;
struct wlr_output;

namespace seaside {

class Desktop;
class Scene;
class TtyInput;
struct SessionLockState;

// Lets lock screens such as swaylock hide the desktop through
// ext_session_lock_v1. Only the lock screen that holds the lock can end it. If
// it crashes, the session stays locked until another one takes over and unlocks.
//
// The desktop disappears, and the keyboard and pointer leave it, at once when a
// lock screen asks. The lock screen is told that the session is locked only
// after no monitor shows the desktop any more. Belongs to the display thread.
// Destroying this never unlocks: the scene and the input stay as they are.
class SessionLock final {
  public:
    struct Hooks {
        // Refuses new locks while false, such as when the session is ending.
        std::function<bool()> available = [] { return true; };
        // Whether every monitor that the scene doesn't draw on is switched off.
        std::function<bool()> others_dark = [] { return true; };
        // Switches a monitor off, and on again if possible. True if it went dark.
        // Must not remove the monitor before it returns.
        std::function<bool(wlr_output *output)> blank = [](wlr_output *) { return false; };
        // The pointer's place, which chooses the monitor to type on.
        std::function<std::pair<double, double>()> pointer = [] { return std::pair{0.0, 0.0}; };
        // Runs with true before anything else can ask for the desktop, and with
        // false once it is visible again.
        std::function<void(bool locked)> changed = [](bool) {};
        // Runs when status() has changed.
        std::function<void()> status_changed = [] {};
    };
    struct Status {
        // No monitor shows the desktop. This is when it is safe to suspend.
        bool locked = false;
        // A lock screen is running. Without one, a new one has to be started.
        bool lock_screen = false;
        bool operator==(const Status &) const = default;
    };

    static std::unique_ptr<SessionLock> create(wl_display *display, Scene &scene, TtyInput &input,
                                               Desktop &desktop, Hooks hooks) noexcept;
    ~SessionLock() noexcept;
    SessionLock(const SessionLock &) = delete;
    SessionLock &operator=(const SessionLock &) = delete;

    // True from the moment a lock is accepted, which is before status().locked.
    bool active() const noexcept;
    Status status() const noexcept;

  private:
    explicit SessionLock(std::unique_ptr<SessionLockState> state) noexcept;
    std::unique_ptr<SessionLockState> state_;
};

} // namespace seaside
#endif
