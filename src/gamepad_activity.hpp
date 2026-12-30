#ifndef SEASIDE_GAMEPAD_ACTIVITY_HPP
#define SEASIDE_GAMEPAD_ACTIVITY_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>

struct wl_event_loop;
struct wl_event_source;
struct input_event;

namespace seaside {

// Buttons, the d-pad and sticks pushed well off center on a game controller.
// Small stick movement and motion sensors do not count, so a resting
// controller cannot keep the displays on.
class GamepadFilter {
  public:
    struct Axis {
        int minimum = 0, maximum = 0;
        // The value at the last movement that counted.
        int last = 0;
    };
    void set_axis(unsigned code, Axis axis) { axes_[code] = axis; }
    // A stick or trigger counts when it moves a quarter of its range.
    bool counts(unsigned type, unsigned code, int value) noexcept;

  private:
    std::map<unsigned, Axis> axes_;
};

// Reports game controller input, which reaches games directly and not the
// compositor. Opens the controllers in the input directory that the user may
// read, without grabbing them, and follows them as they come and go. Each
// report is at most once a second.
class GamepadActivity final {
  public:
    static std::unique_ptr<GamepadActivity> start(wl_event_loop *loop, std::function<void()> input,
                                                  std::filesystem::path directory = "/dev/input");
    ~GamepadActivity();
    GamepadActivity(const GamepadActivity &) = delete;
    GamepadActivity &operator=(const GamepadActivity &) = delete;

    std::size_t devices() const noexcept { return devices_.size(); }

  private:
    struct Device {
        GamepadActivity *owner = nullptr;
        std::string name;
        int fd = -1;
        wl_event_source *source = nullptr;
        GamepadFilter filter;
    };

    GamepadActivity(wl_event_loop *loop, std::function<void()> input,
                    std::filesystem::path directory)
        : loop_(loop), input_(std::move(input)), directory_(std::move(directory)) {}
    static int on_directory(int fd, std::uint32_t mask, void *data) noexcept;
    static int on_device(int fd, std::uint32_t mask, void *data) noexcept;
    void scan() noexcept;
    void open_device(const std::string &name) noexcept;
    void close_device(const std::string &name) noexcept;

    wl_event_loop *loop_;
    std::function<void()> input_;
    std::filesystem::path directory_;
    int inotify_ = -1;
    wl_event_source *watch_ = nullptr;
    // By node name.
    std::map<std::string, Device> devices_;
    std::chrono::steady_clock::time_point reported_{};
};

} // namespace seaside
#endif
