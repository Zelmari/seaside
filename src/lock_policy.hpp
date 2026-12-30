#ifndef SEASIDE_LOCK_POLICY_HPP
#define SEASIDE_LOCK_POLICY_HPP

#include "bindings.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace seaside {

// What still works while the session is locked. Anything that these lists
// don't name is refused, so a new method, event or action is safe until someone
// decides otherwise. tests/unit/lock_policy_test.cpp asks for that decision.

inline constexpr auto methods_while_locked = std::to_array<std::string_view>({
    // They say nothing about windows, and a program needs them to notice the lock.
    "query.version",
    "query.status",
    "events.subscribe",
    // Nothing about windows either, and a lock screen may use the colors.
    "query.colors",
});

inline constexpr auto events_while_locked = std::to_array<std::string_view>({
    "session.lock_changed",
    // These say nothing about windows either, and are never sent again. Window,
    // workspace and output events are: their changes are reported after unlocking.
    "settings.changed",
    "settings.effective_changed",
    "config.error",
    "config.recovered",
    "integration.failed",
    "integration.recovered",
    "colors.changed",
});

// Switching consoles is not an action: see TtyInputObserver::locked_shortcut_pressed.
inline constexpr std::array<ActionKind, 0> actions_while_locked{};

constexpr bool method_works_while_locked(std::string_view method) noexcept {
    return std::ranges::contains(methods_while_locked, method);
}
constexpr bool event_works_while_locked(std::string_view event) noexcept {
    return std::ranges::contains(events_while_locked, event);
}
constexpr bool action_works_while_locked(ActionKind action) noexcept {
    return std::ranges::contains(actions_while_locked, action);
}

} // namespace seaside
#endif
