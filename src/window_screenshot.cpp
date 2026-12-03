#include "window_screenshot.hpp"
#include "storage_fd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <span>
#include <spawn.h>
#include <string_view>
#include <sys/wait.h>
#include <vector>

extern "C" {
#include <sys/pidfd.h>
}

extern char **environ;

namespace seaside {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct TemporaryImage {
    std::string path;
    ~TemporaryImage() { unlink(path.c_str()); }
};

bool wait_for_grim(pid_t pid) {
    const StorageFd handle(pidfd_open(pid, 0));
    const auto deadline = Clock::now() + 5s;
    bool ready = false;
    if (handle.get() >= 0) {
        while (Clock::now() < deadline) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            pollfd child{handle.get(), POLLIN, 0};
            const int polled = poll(&child, 1, static_cast<int>(std::max(0ms, left).count()));
            if (polled >= 0 || errno != EINTR) {
                ready = polled > 0 && (child.revents & POLLIN);
                break;
            }
        }
    }
    if (!ready)
        kill(pid, SIGKILL);
    int status = 0;
    pid_t reaped;
    do {
        reaped = waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    return ready && reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::expected<void, std::string> capture(const std::string &display, const std::string &identifier,
                                         int fd) {
    // Use the same capture client as the desktop screenshot shortcuts. Its
    // toplevel mode selects exactly the opaque foreign-toplevel identifier.
    std::array args{std::string("grim"), std::string("-s"), std::string("1"), std::string("-t"),
                    std::string("png"),  std::string("-T"), identifier,       std::string("-")};
    std::array<char *, args.size() + 1> argv{};
    std::ranges::transform(args, argv.begin(), [](auto &value) { return value.data(); });

    std::string wayland_display = "WAYLAND_DISPLAY=" + display;
    std::vector<char *> environment;
    for (auto **entry = environ; *entry; ++entry) {
        const std::string_view value(*entry);
        if (!value.starts_with("WAYLAND_DISPLAY=") && !value.starts_with("WAYLAND_SOCKET="))
            environment.push_back(*entry);
    }
    environment.push_back(wayland_display.data());
    environment.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0)
        return std::unexpected(std::string(std::strerror(error)));
    error = posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO);
    pid_t pid = -1;
    if (error == 0)
        error = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environment.data());
    posix_spawn_file_actions_destroy(&actions);
    if (error != 0)
        return std::unexpected(std::string("Could not start grim: ") + std::strerror(error));
    if (!wait_for_grim(pid))
        return std::unexpected("Window capture failed or timed out");
    return {};
}

bool matches_png(int fd, std::uint32_t width, std::uint32_t height) {
    constexpr std::array<unsigned char, 16> signature{137, 'P', 'N', 'G', 13,  10,  26,  10,
                                                      0,   0,   0,   13,  'I', 'H', 'D', 'R'};
    constexpr std::array<unsigned char, 12> iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 174, 66, 96, 130};
    std::array<unsigned char, 24> header{};
    std::array<unsigned char, iend.size()> end{};
    const auto size = lseek(fd, 0, SEEK_END);
    if (size < static_cast<off_t>(header.size() + iend.size()) ||
        pread(fd, header.data(), header.size(), 0) != static_cast<ssize_t>(header.size()) ||
        pread(fd, end.data(), end.size(), size - static_cast<off_t>(iend.size())) !=
            static_cast<ssize_t>(end.size()) ||
        !std::ranges::equal(signature, std::span(header).first(signature.size())) || end != iend)
        return false;
    const auto dimension = [&](std::size_t start) {
        std::uint32_t result = 0;
        for (std::size_t byte = start; byte < start + 4; ++byte)
            result = (result << 8) | header[byte];
        return result;
    };
    return width == dimension(16) && height == dimension(20);
}

} // namespace

std::expected<void, std::string>
save_window_screenshot(const std::string &display, const std::string &identifier,
                       std::uint32_t width, std::uint32_t height, const std::string &output,
                       const std::function<std::expected<void, std::string>()> &verify) {
    if (display.empty() || display.front() != '/' || display.contains('\0') || identifier.empty() ||
        identifier.contains('\0') || !width || !height || output.empty())
        return std::unexpected("Invalid window capture source or output");
    TemporaryImage image{
        (std::filesystem::path(output).parent_path() / ".seaside-screenshot.XXXXXX").string()};
    StorageFd file(mkostemp(image.path.data(), O_CLOEXEC));
    if (file.get() < 0) {
        image.path.clear();
        return std::unexpected(std::string("Could not stage screenshot: ") + std::strerror(errno));
    }
    if (auto captured = capture(display, identifier, file.get()); !captured)
        return captured;
    if (!matches_png(file.get(), width, height))
        return std::unexpected("Captured PNG did not match the requested frame dimensions");
    if (auto current = verify(); !current)
        return current;
    if (fsync(file.get()) < 0 || file.close() < 0 || rename(image.path.c_str(), output.c_str()) < 0)
        return std::unexpected(std::string("Could not save screenshot: ") + std::strerror(errno));
    image.path.clear();
    return {};
}

} // namespace seaside
