#include "session_commands.hpp"
#include "cursor_environment.hpp"
#include "file_limit.hpp"
#include "storage_fd.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>

extern "C" {
#include <sys/pidfd.h>
}

extern char **environ;

namespace seaside {

SessionCommands::SessionCommands(wl_event_loop *loop, std::string_view wayland_display,
                                 std::string_view control_socket, std::string_view x_display,
                                 std::string_view x_authority)
    : loop_(loop) {
    for (auto **entry = environ; *entry; ++entry) {
        const std::string_view value(*entry);
        if (!value.starts_with("WAYLAND_SOCKET=") && !value.starts_with("WAYLAND_DISPLAY=") &&
            !value.starts_with("SEASIDE_SOCKET=") && !value.starts_with("DISPLAY=") &&
            !value.starts_with("XAUTHORITY=") && !value.starts_with("XDG_CURRENT_DESKTOP=") &&
            !value.starts_with("XDG_SESSION_TYPE=") &&
            !value.starts_with("DBUS_SESSION_BUS_ADDRESS=")) {
            values_.emplace_back(value);
        }
    }
    inherited_environment_size_ = values_.size();
    values_.push_back("WAYLAND_DISPLAY=" + std::string(wayland_display));
    values_.push_back("SEASIDE_SOCKET=" + std::string(control_socket));
    if (!x_display.empty()) {
        values_.push_back("DISPLAY=" + std::string(x_display));
        values_.push_back("XAUTHORITY=" + std::string(x_authority));
    }
    values_.emplace_back("XDG_CURRENT_DESKTOP=Seaside");
    values_.emplace_back("XDG_SESSION_TYPE=wayland");
    values_.push_back("DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/" + std::to_string(getuid()) +
                      "/bus");
    index_environment();
}

SessionCommands::~SessionCommands() = default;

void SessionCommands::SourceDeleter::operator()(wl_event_source *source) const noexcept {
    wl_event_source_remove(source);
}

void SessionCommands::index_environment() {
    environment_.clear();
    for (auto &value : values_) {
        environment_.push_back(value.data());
    }
    environment_.push_back(nullptr);
}

void SessionCommands::set_cursor(std::string_view theme, int size) {
    inherited_environment_size_ += set_cursor_variables(values_, theme, size);
    index_environment();
}

std::expected<pid_t, int> SessionCommands::launch(const std::string &command, ColorScheme scheme,
                                                  Ended ended) {
    std::string line = command;
    if (command == "foot") {
        line = "exec foot";
    } else if ((command == "wofi --show drun" || command == "seaside-clipboard pick") &&
               !std::getenv("GTK_THEME")) {
        // Wofi, a GTK3 app, does not consume the standard appearance key.
        line.insert(0,
                    scheme == ColorScheme::dark ? "GTK_THEME=Adwaita:dark " : "GTK_THEME=Adwaita ");
    }
    char *const argv[]{const_cast<char *>("sh"), const_cast<char *>("-c"), line.data(), nullptr};
    return spawn("/bin/sh", argv, environment_.data(), std::move(ended));
}

std::expected<pid_t, int> SessionCommands::launch_workspace(const nlohmann::json &command,
                                                            int wayland_fd,
                                                            std::string_view runtime) {
    std::vector<char *> argv;
    for (const auto &part : command) {
        argv.push_back(const_cast<char *>(part.get_ref<const std::string &>().c_str()));
    }
    argv.push_back(nullptr);
    std::vector<char *> env;
    for (std::size_t i = 0; i < inherited_environment_size_; ++i) {
        const std::string_view variable(values_[i]);
        if (!variable.starts_with("XDG_RUNTIME_DIR=") &&
            !variable.starts_with("XDG_ACTIVATION_TOKEN=") &&
            !variable.starts_with("DESKTOP_STARTUP_ID=") &&
            !variable.starts_with("GTK_USE_PORTAL=") && !variable.starts_with("PIPEWIRE_REMOTE=") &&
            !variable.starts_with("PULSE_SERVER=")) {
            env.push_back(values_[i].data());
        }
    }
    auto private_runtime = "XDG_RUNTIME_DIR=" + std::string(runtime);
    std::string socket = "WAYLAND_SOCKET=3";
    std::string display = "WAYLAND_DISPLAY=seaside-workspace";
    std::string type = "XDG_SESSION_TYPE=wayland";
    std::string bus = "DBUS_SESSION_BUS_ADDRESS=unix:path=/dev/null";
    std::string portal = "GTK_USE_PORTAL=0";
    for (auto *value : {&private_runtime, &socket, &display, &type, &bus, &portal}) {
        env.push_back(value->data());
    }
    env.push_back(nullptr);
    return spawn(argv.front(), argv.data(), env.data(), {}, wayland_fd);
}

int SessionCommands::on_exit(int, std::uint32_t, void *self) noexcept {
    static_cast<SessionCommands *>(self)->reap();
    return 0;
}

void SessionCommands::reap() noexcept {
    for (std::size_t i = 0; i < children_.size();) {
        int status = 0;
        const auto pid = children_[i].pid;
        const auto reaped = waitpid(pid, &status, WNOHANG);
        if (reaped != pid && (reaped >= 0 || errno != ECHILD)) {
            ++i;
            continue;
        }
        if (reaped == pid && (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
            std::fprintf(stderr, "seaside: command pid=%d wait-status=%d\n", reaped, status);
        }
        const auto ended = std::move(children_[i].ended);
        children_.erase(children_.begin() + static_cast<std::ptrdiff_t>(i));
        if (ended) {
            try {
                ended(); // It may start another command.
            } catch (...) {
                std::fprintf(stderr, "seaside: could not handle the end of command pid=%d\n", pid);
            }
        }
    }
}

bool SessionCommands::running(pid_t child) const noexcept {
    return std::ranges::contains(children_, child, &Child::pid);
}

void SessionCommands::terminate(pid_t child) const noexcept {
    // Every command leads its own session, so its process group has its ID. An
    // unreaped child keeps that ID from being reused.
    if (running(child)) {
        kill(-child, SIGTERM);
    }
}

std::expected<pid_t, int> SessionCommands::spawn(const char *program, char *const *argv,
                                                 char *const *env, Ended ended, int wayland_fd) {
    // Reserve the reaper slot before a child can start.
    auto &child = children_.emplace_back();
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    const int attr_status = posix_spawnattr_init(&attr);
    const int action_status = posix_spawn_file_actions_init(&actions);
    int error = attr_status ? attr_status : action_status;
    if (!error) {
        sigset_t reset, unblocked;
        sigemptyset(&reset);
        sigemptyset(&unblocked);
        for (const int signal : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) {
            sigaddset(&reset, signal);
        }
        error = posix_spawnattr_setsigdefault(&attr, &reset);
        if (!error) {
            error = posix_spawnattr_setsigmask(&attr, &unblocked);
        }
        if (!error) {
            error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF |
                                                        POSIX_SPAWN_SETSIGMASK);
        }
        if (!error && wayland_fd >= 0) {
            error = posix_spawn_file_actions_adddup2(&actions, wayland_fd, 3);
        }
        if (!error) {
            error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                                     O_RDONLY | O_NOCTTY, 0);
        }
        if (!error) {
            // Close DRM, input and service descriptors in either launch mode.
            error = posix_spawn_file_actions_addclosefrom_np(&actions, wayland_fd >= 0 ? 4 : 3);
        }
        if (!error) {
            const UsualFileLimit limit;
            error = posix_spawnp(&child.pid, program, &actions, &attr, argv, env);
        }
    }
    if (!action_status) {
        posix_spawn_file_actions_destroy(&actions);
    }
    if (!attr_status) {
        posix_spawnattr_destroy(&attr);
    }
    if (error) {
        children_.pop_back();
        return std::unexpected(error);
    }
    child.ended = std::move(ended);
    // The event loop keeps its own copy of the descriptor.
    if (const StorageFd exit(pidfd_open(child.pid, 0)); exit.get() >= 0) {
        child.exit.reset(wl_event_loop_add_fd(loop_, exit.get(), WL_EVENT_READABLE, on_exit, this));
    }
    if (!child.exit) {
        // It is collected when another command ends.
        std::fprintf(stderr, "seaside: could not watch command pid=%d\n", child.pid);
    }
    return child.pid;
}

Autostart::Autostart(wl_event_loop *loop, std::vector<std::string> commands, Launch launch,
                     std::chrono::milliseconds delay)
    : commands_(std::move(commands)), launch_(std::move(launch)), delay_(delay),
      deadline_(loop, [this] { run(); }) {}

void Autostart::ready() noexcept {
    if (!commands_.empty()) {
        deadline_.set(delay_);
    }
}

void Autostart::run() {
    deadline_.clear();
    for (const auto &command : std::exchange(commands_, {})) {
        launch_(command);
    }
}

void Autostart::cancel() noexcept {
    deadline_.clear();
    commands_.clear();
}

BackgroundCommand::BackgroundCommand(wl_event_loop *loop, SessionCommands &commands,
                                     std::string command, std::chrono::milliseconds retry_delay)
    : commands_(commands), command_(std::move(command)),
      retry_(loop, [this] { start(); },
             {.after_fault = retry_delay, .first = retry_delay, .longest = longest_retry_delay}) {}

void BackgroundCommand::set_wanted(bool wanted) {
    if (wanted == wanted_) {
        return;
    }
    wanted_ = wanted;
    retry_.succeeded();
    if (wanted) {
        // A child that is still ending starts again from ended().
        if (!child_) {
            start();
        }
    } else if (child_ && !stopping_) {
        commands_.terminate(*child_);
        stopping_ = true;
    }
}

void BackgroundCommand::start() {
    started_ = std::chrono::steady_clock::now();
    std::expected<pid_t, int> child = std::unexpected(ENOMEM);
    try {
        child = commands_.launch(command_, ColorScheme::dark, [this] { ended(); });
    } catch (...) {
        // Out of memory. Try again later, like after any failed launch.
    }
    if (child) {
        child_ = *child;
    } else {
        retry_.failed();
    }
}

void BackgroundCommand::ended() {
    child_.reset();
    const bool asked = std::exchange(stopping_, false);
    if (!wanted_) {
        return;
    }
    if (asked) {
        start();
        return;
    }
    if (std::chrono::steady_clock::now() - started_ > longest_retry_delay) {
        retry_.succeeded(); // It worked, so do not hold earlier failures against it.
    }
    retry_.failed();
}

} // namespace seaside
