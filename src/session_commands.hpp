#ifndef SEASIDE_SESSION_COMMANDS_HPP
#define SEASIDE_SESSION_COMMANDS_HPP

#include "config.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace seaside {

// Starts session commands with the session's display, control socket and,
// when X11 is available, its display and authority. Children are reaped later.
class SessionCommands {
  public:
    SessionCommands(std::string_view wayland_display, std::string_view control_socket,
                    std::string_view x_display = {}, std::string_view x_authority = {});

    // Applies to commands started from now on.
    void set_cursor(std::string_view theme, int size);

    std::expected<pid_t, int> launch(const std::string &command, ColorScheme scheme);
    // Runs argv with only the private Wayland connection on descriptor 3.
    std::expected<pid_t, int> launch_workspace(const nlohmann::json &command, int wayland_fd,
                                               std::string_view runtime);
    void reap() noexcept;

  private:
    void index_environment();
    std::expected<pid_t, int> spawn(const char *program, char *const *argv, char *const *env,
                                    int wayland_fd = -1);

    std::vector<std::string> values_;
    std::size_t inherited_environment_size_ = 0;
    std::vector<char *> environment_;
    std::vector<pid_t> children_;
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

} // namespace seaside
#endif
