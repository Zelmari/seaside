#ifndef SEASIDE_SESSION_IDLE_HPP
#define SEASIDE_SESSION_IDLE_HPP

#include <functional>
#include <memory>
#include <set>
#include <sys/types.h>

namespace seaside {

class SessionBus;

// What the session bus says about staying awake. Seaside answers
// org.freedesktop.ScreenSaver, which apps such as browsers, SDL games and the
// GTK Inhibit portal use to keep the screen on, and follows MPRIS players to
// learn which processes play media. Uses the compositor's login bus; destroy
// before replacing the bus.
class IdleBus final {
  public:
    struct Events {
        // An inhibitor or a playing player came or went.
        std::function<void()> changed;
        // An app reported user activity, as xdg-screensaver reset does.
        std::function<void()> activity;
    };

    static std::unique_ptr<IdleBus> start(SessionBus &bus, Events events) noexcept;
    ~IdleBus();
    IdleBus(const IdleBus &) = delete;
    IdleBus &operator=(const IdleBus &) = delete;

    bool inhibited() const noexcept;
    // Processes with an MPRIS player whose PlaybackStatus is Playing.
    std::set<pid_t> playing() const;

  private:
    struct Impl;
    explicit IdleBus(std::shared_ptr<Impl> impl) noexcept;
    std::shared_ptr<Impl> impl_;
};

} // namespace seaside
#endif
