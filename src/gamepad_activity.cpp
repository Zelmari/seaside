#include "gamepad_activity.hpp"

#include <array>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <linux/input.h>
#include <string_view>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wayland-server-core.h>

namespace seaside {
namespace {

using namespace std::chrono_literals;

constexpr std::size_t bit_words(unsigned bits) {
    return bits / (CHAR_BIT * sizeof(long)) + 1;
}

template <std::size_t N> bool has_bit(const std::array<unsigned long, N> &bits, unsigned bit) {
    constexpr unsigned word = CHAR_BIT * sizeof(unsigned long);
    return bit / word < N && (bits[bit / word] >> (bit % word)) & 1UL;
}

} // namespace

bool GamepadFilter::counts(unsigned type, unsigned code, int value) noexcept {
    if (type == EV_KEY)
        return value == 1;
    if (type != EV_ABS)
        return false;
    if (code >= ABS_HAT0X && code <= ABS_HAT3Y)
        return value != 0;
    const auto found = axes_.find(code);
    if (found == axes_.end())
        return false;
    auto &axis = found->second;
    const long range = long(axis.maximum) - axis.minimum;
    if (range <= 0 || std::labs(long(value) - axis.last) * 4 <= range)
        return false;
    axis.last = value;
    return true;
}

std::unique_ptr<GamepadActivity> GamepadActivity::start(wl_event_loop *loop,
                                                        std::function<void()> input,
                                                        std::filesystem::path directory) {
    auto activity = std::unique_ptr<GamepadActivity>(
        new GamepadActivity(loop, std::move(input), std::move(directory)));
    activity->inotify_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (activity->inotify_ < 0)
        return {};
    // Access arrives as an attribute change after the node appears.
    if (inotify_add_watch(activity->inotify_, activity->directory_.c_str(),
                          IN_CREATE | IN_ATTRIB | IN_DELETE | IN_MOVED_TO) < 0)
        return {};
    activity->watch_ = wl_event_loop_add_fd(loop, activity->inotify_, WL_EVENT_READABLE,
                                            on_directory, activity.get());
    if (!activity->watch_)
        return {};
    activity->scan();
    return activity;
}

GamepadActivity::~GamepadActivity() {
    while (!devices_.empty())
        close_device(devices_.begin()->first);
    if (watch_)
        wl_event_source_remove(watch_);
    if (inotify_ >= 0)
        close(inotify_);
}

void GamepadActivity::scan() noexcept {
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(directory_, error)) {
        const auto name = entry.path().filename().string();
        if (name.starts_with("event"))
            open_device(name);
    }
}

void GamepadActivity::open_device(const std::string &name) noexcept try {
    if (devices_.contains(name))
        return;
    const auto path = directory_ / name;
    const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    std::array<unsigned long, bit_words(KEY_MAX)> keys{};
    std::array<unsigned long, bit_words(ABS_MAX)> axes{};
    std::array<unsigned long, bit_words(INPUT_PROP_MAX)> props{};
    bool gamepad = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys.data()) >= 0 &&
                   ioctl(fd, EVIOCGPROP(sizeof props), props.data()) >= 0 &&
                   !has_bit(props, INPUT_PROP_ACCELEROMETER);
    if (gamepad) {
        gamepad = false;
        for (unsigned code = BTN_JOYSTICK; code <= BTN_THUMBR && !gamepad; ++code)
            gamepad = has_bit(keys, code);
    }
    if (!gamepad) {
        close(fd);
        return;
    }
    Device device{this, name, fd, nullptr, {}};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof axes), axes.data()) >= 0) {
        for (unsigned code = ABS_X; code <= ABS_BRAKE; ++code) {
            input_absinfo info{};
            if (has_bit(axes, code) && ioctl(fd, EVIOCGABS(code), &info) >= 0)
                device.filter.set_axis(code, {info.minimum, info.maximum, info.value});
        }
    }
    auto [entry, inserted] = devices_.emplace(name, std::move(device));
    entry->second.source =
        wl_event_loop_add_fd(loop_, fd, WL_EVENT_READABLE, on_device, &entry->second);
    if (!entry->second.source)
        close_device(name);
} catch (...) {
}

void GamepadActivity::close_device(const std::string &name) noexcept {
    const auto found = devices_.find(name);
    if (found == devices_.end())
        return;
    if (found->second.source)
        wl_event_source_remove(found->second.source);
    close(found->second.fd);
    devices_.erase(found);
}

int GamepadActivity::on_directory(int fd, std::uint32_t, void *data) noexcept try {
    auto &self = *static_cast<GamepadActivity *>(data);
    alignas(inotify_event) char buffer[4096];
    ssize_t length;
    while ((length = read(fd, buffer, sizeof buffer)) > 0) {
        for (char *at = buffer; at < buffer + length;) {
            const auto *event = reinterpret_cast<const inotify_event *>(at);
            at += sizeof(inotify_event) + event->len;
            if (event->len == 0)
                continue;
            const std::string name(event->name);
            if (!name.starts_with("event"))
                continue;
            if (event->mask & IN_DELETE)
                self.close_device(name);
            else
                self.open_device(name);
        }
    }
    return 0;
} catch (...) {
    return 0;
}

int GamepadActivity::on_device(int fd, std::uint32_t mask, void *data) noexcept {
    auto &device = *static_cast<Device *>(data);
    auto &self = *device.owner;
    bool counted = false;
    input_event events[64];
    ssize_t length;
    while ((length = read(fd, events, sizeof events)) > 0) {
        for (std::size_t i = 0; i < std::size_t(length) / sizeof(input_event); ++i)
            counted |= device.filter.counts(events[i].type, events[i].code, events[i].value);
    }
    const bool gone = (length < 0 && errno != EAGAIN && errno != EINTR) ||
                      (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR));
    if (counted) {
        const auto now = std::chrono::steady_clock::now();
        if (now - self.reported_ >= 1s) {
            self.reported_ = now;
            if (self.input_)
                self.input_();
        }
    }
    if (gone)
        self.close_device(std::string(device.name));
    return 0;
}

} // namespace seaside
