#include "idle_policy.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace seaside {
namespace {

constexpr char lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
}

} // namespace

bool idle_pattern_matches(std::string_view pattern, std::string_view text) noexcept {
    // Iterative matching with one backtrack point for the last star.
    std::size_t p = 0, t = 0, star = std::string_view::npos, resume = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || lower(pattern[p]) == lower(text[t]))) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            resume = t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

bool window_keeps_awake(const IdleRules &rules, const IdleWindow &window,
                        WindowRect output) noexcept {
    if (window.fullscreen)
        return true;
    if (rules.games) {
        const auto &box = window.geometry;
        if (window.floating && output.width > 0 && output.height > 0 && box.x <= output.x &&
            box.y <= output.y && box.x + box.width >= output.x + output.width &&
            box.y + box.height >= output.y + output.height)
            return true;
        if (!window.app_id.empty() &&
            std::ranges::any_of(rules.game_app_ids, [&](const std::string &pattern) {
                return idle_pattern_matches(pattern, window.app_id);
            }))
            return true;
    }
    return rules.media && rules.playing && window.pid > 0 && rules.playing->contains(window.pid);
}

std::uint32_t InhibitCookies::add(std::string_view owner) noexcept try {
    if (cookies_.size() >= max_cookies)
        return 0;
    while (next_ == 0 || cookies_.contains(next_))
        ++next_;
    const auto cookie = next_++;
    cookies_.emplace(cookie, owner);
    return cookie;
} catch (...) {
    return 0;
}

bool InhibitCookies::remove(std::uint32_t cookie, std::string_view owner) noexcept {
    const auto found = cookies_.find(cookie);
    if (found == cookies_.end() || found->second != owner)
        return false;
    cookies_.erase(found);
    return true;
}

bool InhibitCookies::drop_owner(std::string_view owner) noexcept {
    return std::erase_if(cookies_, [&](const auto &entry) { return entry.second == owner; }) > 0;
}

bool PlayingPlayers::set_playing(std::string_view owner, bool playing) noexcept try {
    if (auto found = players_.find(owner); found != players_.end()) {
        return std::exchange(found->second.playing, playing) != playing;
    }
    if (players_.size() >= max_players)
        return false;
    players_.emplace(owner, Player{playing, 0});
    return false; // No process is known yet.
} catch (...) {
    return false;
}

bool PlayingPlayers::set_pid(std::string_view owner, pid_t pid) noexcept {
    const auto found = players_.find(owner);
    if (found == players_.end() || found->second.pid == pid)
        return false;
    found->second.pid = pid;
    return found->second.playing;
}

bool PlayingPlayers::drop(std::string_view owner) noexcept {
    const auto found = players_.find(owner);
    if (found == players_.end())
        return false;
    const bool was_playing = found->second.playing && found->second.pid > 0;
    players_.erase(found);
    return was_playing;
}

bool PlayingPlayers::has_pid(std::string_view owner) const noexcept {
    const auto found = players_.find(owner);
    return found != players_.end() && found->second.pid > 0;
}

std::set<pid_t> PlayingPlayers::playing() const {
    std::set<pid_t> result;
    for (const auto &[owner, player] : players_)
        if (player.playing && player.pid > 0)
            result.insert(player.pid);
    return result;
}

} // namespace seaside
