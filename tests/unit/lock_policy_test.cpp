#include "ipc_protocol.hpp"
#include "lock_policy.hpp"

#include <array>
#include <gtest/gtest.h>
#include <map>
#include <string_view>

namespace seaside {
namespace {

// A new method, event or action is refused while the session is locked. These
// tables only make sure that somebody has thought about it: add the new name
// here, and to lock_policy.hpp as well if it says and does nothing that a person
// without the password must not see or do.
enum class While { locked, unlocked };
using enum While;

const std::map<std::string_view, While> methods{
    {"query.version", locked},
    {"query.status", locked},
    {"events.subscribe", locked},
    {"query.bindings", unlocked},
    {"query.outputs", unlocked},
    {"query.workspaces", unlocked},
    {"query.windows", unlocked},
    {"query.window_icon", unlocked},
    {"query.window_capture", unlocked},
    {"query.focus", unlocked},
    {"query.config", unlocked},
    {"query.diagnostics", unlocked},
    {"query.night_light", unlocked},
    {"query.adaptive_sync", unlocked},
    {"query.tearing", unlocked},
    {"query.settings", unlocked},
    // A lock screen may use the wallpaper colors.
    {"query.colors", locked},
    {"action.focus", unlocked},
    {"action.cycle_focus_mru", unlocked},
    {"action.workspace_select", unlocked},
    {"action.output_focus", unlocked},
    {"action.window_focus", unlocked},
    {"action.window_to_workspace", unlocked},
    {"action.window_to_output", unlocked},
    {"action.window_move_background", unlocked},
    {"action.launch_workspace", unlocked},
    {"action.scratchpad_toggle", unlocked},
    {"action.window_to_scratchpad", unlocked},
    {"action.window_toggle_tiling", unlocked},
    {"action.window_toggle_pin", unlocked},
    {"action.window_toggle_always_on_top", unlocked},
    {"action.window_toggle_maximize", unlocked},
    {"action.window_toggle_fullscreen", unlocked},
    {"action.window_close", unlocked},
    {"action.window_move", unlocked},
    {"action.window_swap", unlocked},
    {"action.window_resize", unlocked},
    {"action.night_light_set", unlocked},
    {"action.settings_update", unlocked},
    {"action.exit", unlocked},
    {"automation.open", unlocked},
    {"automation.status", unlocked},
    {"automation.move", unlocked},
    {"automation.click", unlocked},
    {"automation.button", unlocked},
    {"automation.scroll", unlocked},
    {"automation.key", unlocked},
    {"automation.cancel", unlocked},
    {"trace.start", unlocked},
    {"trace.stop", unlocked},
    {"trace.export", unlocked},
};

const std::map<std::string_view, While> events{
    {"session.lock_changed", locked},
    {"settings.changed", locked},
    {"settings.effective_changed", locked},
    {"config.error", locked},
    {"config.recovered", locked},
    {"integration.failed", locked},
    {"integration.recovered", locked},
    {"window.mapped", unlocked},
    {"window.unmapped", unlocked},
    {"window.destroyed", unlocked},
    {"window.changed", unlocked},
    {"window.metadata_changed", unlocked},
    {"window.focused", unlocked},
    {"window.attention", unlocked},
    {"workspace.changed", unlocked},
    {"output.changed", unlocked},
    {"colors.changed", locked},
};

const std::map<std::string_view, While> actions{
    {"toggle_window_tiling", unlocked},
    {"focus", unlocked},
    {"cycle_focus_mru", unlocked},
    {"move_window", unlocked},
    {"resize_window", unlocked},
    {"swap_window", unlocked},
    {"workspace", unlocked},
    {"move_to_workspace", unlocked},
    {"toggle_scratchpad", unlocked},
    {"move_to_scratchpad", unlocked},
    {"focus_monitor", unlocked},
    {"move_to_monitor", unlocked},
    {"toggle_window_pin", unlocked},
    {"toggle_window_always_on_top", unlocked},
    {"toggle_window_maximize", unlocked},
    {"toggle_window_fullscreen", unlocked},
    {"close_window", unlocked},
    {"night_light", unlocked},
    {"adaptive_sync", unlocked},
    {"media_play_pause", unlocked},
    {"media_previous", unlocked},
    {"media_next", unlocked},
    {"exit", unlocked},
    {"exec", unlocked},
};

void check(const std::map<std::string_view, While> &decided, std::string_view name, bool works) {
    const auto entry = decided.find(name);
    ASSERT_NE(entry, decided.end())
        << name << " is new. Decide whether it works while the session is locked.";
    EXPECT_EQ(works, entry->second == locked) << name;
}

TEST(LockPolicy, EveryMethodHasBeenConsidered) {
    for (const auto name : ipc::method_names()) {
        check(methods, name, method_works_while_locked(name));
    }
    EXPECT_EQ(methods.size(), ipc::method_names().size());
}

TEST(LockPolicy, EveryEventHasBeenConsidered) {
    for (const auto name : ipc::event_names()) {
        check(events, name, event_works_while_locked(name));
    }
    EXPECT_EQ(events.size(), ipc::event_names().size());
}

TEST(LockPolicy, EveryShortcutActionHasBeenConsidered) {
    for (const auto &action : action_names()) {
        check(actions, action.name, action_works_while_locked(action.kind));
    }
    EXPECT_EQ(actions.size(), action_names().size());
}

TEST(LockPolicy, UnknownNamesAreRefused) {
    EXPECT_FALSE(method_works_while_locked("query.something_new"));
    EXPECT_FALSE(method_works_while_locked(""));
    EXPECT_FALSE(event_works_while_locked("window.something_new"));
}

} // namespace
} // namespace seaside
