#ifndef SEASIDE_IDLE_POLICY_HPP
#define SEASIDE_IDLE_POLICY_HPP

#include "layout.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace seaside {

// Matches an app ID against a pattern where * stands for any text and ? for
// one character. Letters match regardless of case.
bool idle_pattern_matches(std::string_view pattern, std::string_view text) noexcept;

// A window shown on a monitor, as the idle policy sees it.
struct IdleWindow {
    std::string_view app_id{};
    // The Wayland client's process, or 0 when unknown.
    pid_t pid = 0;
    WindowRect geometry{};
    bool fullscreen = false;
    // Neither tiled nor maximized: a borderless game sizes its own window.
    bool floating = false;
};

struct IdleRules {
    bool games = true;
    std::span<const std::string> game_app_ids{};
    bool media = true;
    // Processes with an MPRIS player that is playing.
    const std::set<pid_t> *playing = nullptr;
};

// Whether this visible window keeps the displays on: a fullscreen window, a
// floating window that covers the whole monitor (borderless games), a window
// whose app ID matches a game pattern, or the window of a playing media player.
bool window_keeps_awake(const IdleRules &rules, const IdleWindow &window,
                        WindowRect output) noexcept;

// Requests from org.freedesktop.ScreenSaver.Inhibit. Each belongs to the bus
// connection that made it and ends when that connection goes away.
class InhibitCookies {
  public:
    static constexpr std::size_t max_cookies = 256;

    // Returns 0 when full.
    std::uint32_t add(std::string_view owner) noexcept;
    bool remove(std::uint32_t cookie, std::string_view owner) noexcept;
    bool drop_owner(std::string_view owner) noexcept;
    bool empty() const noexcept { return cookies_.empty(); }
    std::size_t size() const noexcept { return cookies_.size(); }
    void clear() noexcept { cookies_.clear(); }

  private:
    std::map<std::uint32_t, std::string> cookies_;
    std::uint32_t next_ = 1;
};

// MPRIS players by bus connection: whether each plays and its process.
class PlayingPlayers {
  public:
    static constexpr std::size_t max_players = 64;

    // Each returns whether the set of playing processes may have changed.
    bool set_playing(std::string_view owner, bool playing) noexcept;
    bool set_pid(std::string_view owner, pid_t pid) noexcept;
    bool drop(std::string_view owner) noexcept;
    bool knows(std::string_view owner) const noexcept { return players_.contains(owner); }
    bool has_pid(std::string_view owner) const noexcept;
    std::set<pid_t> playing() const;
    void clear() noexcept { players_.clear(); }

  private:
    struct Player {
        bool playing = false;
        pid_t pid = 0;
    };
    std::map<std::string, Player, std::less<>> players_;
};

} // namespace seaside
#endif
