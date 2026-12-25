#ifndef SEASIDE_SESSION_COMMANDS_HPP
#define SEASIDE_SESSION_COMMANDS_HPP

#include "config.hpp"
#include "deadline.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

struct wl_event_loop;
struct wl_event_source;

namespace seaside {

// Starts session commands with the session's display, control socket and,
// when X11 is available, its display and authority. The event loop reports
// when one ends, so that it leaves no zombie.
class SessionCommands {
  public:
    using Ended = std::function<void()>;

    SessionCommands(wl_event_loop *loop, std::string_view wayland_display,
                    std::string_view control_socket, std::string_view x_display = {},
                    std::string_view x_authority = {});
    ~SessionCommands();
    SessionCommands(const SessionCommands &) = delete;
    SessionCommands &operator=(const SessionCommands &) = delete;

    // Applies to commands started from now on.
    void set_cursor(std::string_view theme, int size);

    // `ended` runs once the command has ended and its process is collected.
    std::expected<pid_t, int> launch(const std::string &command, ColorScheme scheme,
                                     Ended ended = {});
    // Runs argv with only the private Wayland connection on descriptor 3.
    std::expected<pid_t, int> launch_workspace(const nlohmann::json &command, int wayland_fd,
                                               std::string_view runtime);
    // Collects every child that has ended. The event loop does this by itself.
    void reap() noexcept;
    // False once reap() has collected the child.
    bool running(pid_t child) const noexcept;
    // Asks a running child and everything it started to end.
    void terminate(pid_t child) const noexcept;

  private:
    struct SourceDeleter {
        void operator()(wl_event_source *source) const noexcept;
    };
    struct Child {
        pid_t pid = 0;
        Ended ended;
        std::unique_ptr<wl_event_source, SourceDeleter> exit;
    };

    void index_environment();
    std::expected<pid_t, int> spawn(const char *program, char *const *argv, char *const *env,
                                    Ended ended, int wayland_fd = -1);
    static int on_exit(int fd, std::uint32_t mask, void *self) noexcept;

    wl_event_loop *loop_;
    std::vector<std::string> values_;
    std::size_t inherited_environment_size_ = 0;
    std::vector<char *> environment_;
    std::vector<Child> children_;
};

// The startup command list runs once, at the first of: the portal names being
// claimed, activation failing, or `delay` after the session became ready.
// Later triggers, including a live config reload, start nothing.
class Autostart {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds delay{10};

    explicit Autostart(std::vector<std::string> commands = {}) : commands_(std::move(commands)) {}

    void ready(Clock::time_point now) noexcept {
        if (!commands_.empty()) {
            deadline_ = now + delay;
        }
    }
    bool due(Clock::time_point now) const noexcept { return deadline_ && now >= *deadline_; }

    template <class Launch> void run(Launch &&launch) {
        deadline_.reset();
        for (const auto &command : std::exchange(commands_, {})) {
            launch(command);
        }
    }

  private:
    std::vector<std::string> commands_;
    std::optional<Clock::time_point> deadline_;
};

// Keeps one command running while it is wanted. If it ends by itself, it
// starts again after a delay, which doubles each time it fails quickly.
class BackgroundCommand {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds default_retry_delay{5000};
    static constexpr std::chrono::milliseconds longest_retry_delay{300'000};

    BackgroundCommand(wl_event_loop *loop, SessionCommands &commands, std::string command,
                      std::chrono::milliseconds retry_delay = default_retry_delay);

    void set_wanted(bool wanted);

  private:
    void start();
    void ended();

    SessionCommands &commands_;
    std::string command_;
    const std::chrono::milliseconds first_retry_delay_;
    std::chrono::milliseconds retry_delay_ = first_retry_delay_;
    Clock::time_point started_{};
    Deadline retry_;
    std::optional<pid_t> child_;
    bool wanted_ = false;
    bool stopping_ = false;
};

} // namespace seaside
#endif
