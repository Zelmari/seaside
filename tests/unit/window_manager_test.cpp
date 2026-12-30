#include "window_manager.hpp"

#include <gtest/gtest.h>

namespace seaside {
namespace {

constexpr WindowRect left = {0, 0, 1000, 700};
constexpr WindowRect right = {1000, 0, 800, 600};
constexpr WindowRect top = {0, -600, 800, 600};
constexpr WindowRect usable = {8, 32, 984, 660};
constexpr WindowRect maximized = {20, 44, 960, 636};
constexpr WindowRect client = {0, 0, 320, 200};

// A workspace of the second monitor that a test plugs in.
constexpr WorkspaceId second(WorkspaceId number) {
    return slot_workspace(1, number);
}

WindowId open_window(WindowManager &manager, std::optional<WindowId> parent = {},
                     WindowRect rectangle = client) {
    const auto id = manager.create_window(parent);
    EXPECT_TRUE(id);
    if (!id) {
        return 0;
    }
    EXPECT_TRUE(manager.initialize_window(*id));
    EXPECT_TRUE(manager.map_window(*id, rectangle));
    return *id;
}

TEST(WindowManager, SelectsAndFollowsAcrossOutputsWithoutTransferringDestination) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto left_workspace = manager.focused_workspace();
    ASSERT_TRUE(left_workspace);
    const auto moved = open_window(manager);
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.focus_output_at(1150, 100));
    const auto right_workspace = manager.focused_workspace();
    ASSERT_TRUE(right_workspace);
    ASSERT_NE(left_workspace, right_workspace);
    const auto existing = open_window(manager);

    ASSERT_TRUE(manager.select_workspace(*left_workspace));
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_window(), moved);
    ASSERT_TRUE(manager.move_to_workspace(moved, *right_workspace));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_window(), moved);
    EXPECT_EQ(manager.state().output("left")->shown, left_workspace);
    EXPECT_EQ(manager.state().output("right")->shown, right_workspace);
    EXPECT_EQ(manager.state().window(existing)->home_workspace, *right_workspace);
    EXPECT_FALSE(manager.state().workspace(*left_workspace)->windows.contains(moved));
    EXPECT_TRUE(manager.state().workspace(*right_workspace)->windows.contains(moved));

    ASSERT_TRUE(manager.select_workspace(3));
    ASSERT_TRUE(manager.focus_output("left"));
    ASSERT_TRUE(manager.select_workspace(*right_workspace));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_window(), moved);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, BackgroundMoveKeepsTheShownWorkspacesAndUnrelatedDrag) {
    auto config = default_config();
    config.window.allow_edge_drag = true;
    WindowManager manager(config);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(2));
    const auto parent = open_window(manager);
    const auto dialog = open_window(manager, parent);
    EXPECT_FALSE(manager.move_background_window(parent, second(8)));
    ASSERT_TRUE(manager.select_workspace(1));
    const auto foreground = open_window(manager);
    const auto other = open_window(manager);
    ASSERT_TRUE(manager.begin_move(other));
    ASSERT_TRUE(manager.view(other).unclipped_move);
    EXPECT_FALSE(manager.move_background_window(dialog, second(1)));
    EXPECT_FALSE(manager.move_background_window(dialog, scratchpad_workspace));
    ASSERT_TRUE(manager.move_background_window(dialog, second(8)));
    EXPECT_EQ(manager.state().window(parent)->home_workspace, second(8));
    EXPECT_EQ(manager.state().window(dialog)->home_workspace, second(8));
    EXPECT_EQ(manager.focused_window(), other);
    EXPECT_EQ(manager.state().output("left")->shown, 1U);
    EXPECT_EQ(manager.state().output("right")->shown, second(1));
    EXPECT_TRUE(manager.view(other).unclipped_move);
    manager.cancel_move(other);

    ASSERT_TRUE(manager.select_workspace(second(8)));
    ASSERT_TRUE(manager.toggle_pin(parent));
    ASSERT_TRUE(manager.select_workspace(second(1)));
    ASSERT_TRUE(manager.select_workspace(1));
    EXPECT_FALSE(manager.move_background_window(dialog, 3));
    EXPECT_TRUE(manager.view(parent).visible);
    EXPECT_EQ(manager.focused_window(), other);
    EXPECT_TRUE(manager.view(foreground).visible);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, GivesEveryOutputTenWorkspacesAndAdmitsAtMostTwoOutputs) {
    WindowManager manager;
    ASSERT_EQ(manager.state().workspaces().size(), workspace_count);
    for (WorkspaceId id = 1; id <= workspace_count; ++id) {
        ASSERT_NE(manager.state().workspace(id), nullptr);
        EXPECT_FALSE(manager.workspace_output(id));
    }
    EXPECT_FALSE(manager.select_workspace(1));
    ASSERT_TRUE(manager.add_output("left", left, left));
    EXPECT_EQ(manager.focused_workspace(), 1U);
    for (WorkspaceId id = 1; id <= workspace_count; ++id) {
        EXPECT_EQ(manager.workspace_output(id), "left");
        EXPECT_EQ(manager.workspace_on("left", id), id);
    }
    EXPECT_FALSE(manager.select_workspace(0));
    EXPECT_FALSE(manager.select_workspace(workspace_count + 1));
    EXPECT_FALSE(manager.workspace_on("left", 0));
    EXPECT_FALSE(manager.workspace_on("left", workspace_count + 1));
    EXPECT_FALSE(manager.next_output(1));

    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_EQ(manager.state().workspaces().size(), workspace_count * 2);
    EXPECT_EQ(manager.state().output("left")->shown, 1U);
    EXPECT_EQ(manager.state().output("right")->shown, manager.workspace_on("right", 1));
    for (WorkspaceId number = 1; number <= workspace_count; ++number) {
        const auto id = manager.workspace_on("right", number);
        ASSERT_TRUE(id);
        EXPECT_EQ(*id, workspace_count + number);
        EXPECT_EQ(workspace_number(*id), number);
        EXPECT_EQ(manager.workspace_output(number), "left");
        EXPECT_EQ(manager.workspace_output(*id), "right");
    }
    EXPECT_FALSE(manager.add_output("top", top, top, true));
    EXPECT_EQ(manager.primary_output(), "left");
    EXPECT_EQ(manager.state().output_count(), 2U);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, LastFocusedOrdersWindowsByKeyboardUse) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto first = open_window(manager);
    const auto second = open_window(manager);
    const auto third = open_window(manager);
    manager.record_seat_focus(first);
    manager.record_seat_focus(third);
    manager.record_seat_focus(second);
    ASSERT_TRUE(manager.last_focused(first) && manager.last_focused(second) &&
                manager.last_focused(third));
    EXPECT_GT(*manager.last_focused(second), *manager.last_focused(third));
    EXPECT_GT(*manager.last_focused(third), *manager.last_focused(first));
    // A panel takes the keyboard, then the same window gets it back.
    manager.record_seat_focus(std::nullopt);
    const auto before = *manager.last_focused(second);
    manager.record_seat_focus(second);
    EXPECT_GT(*manager.last_focused(second), before);
    // A window that maps again starts without a history.
    ASSERT_TRUE(manager.unmap_window(first));
    EXPECT_FALSE(manager.last_focused(first));
    EXPECT_FALSE(manager.last_focused(9999));
}

TEST(WindowManager, TogglesTheScratchpadOnTheFocusedOutputAndRestoresFocus) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(3));
    const auto normal = open_window(manager);
    ASSERT_TRUE(manager.select_workspace(second(8)));
    const auto secondary = open_window(manager);
    ASSERT_FALSE(manager.workspace_owner(scratchpad_workspace));
    ASSERT_TRUE(manager.focus_output("left"));
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_workspace(), scratchpad_workspace);
    EXPECT_FALSE(manager.focused_window());
    EXPECT_FALSE(manager.view(normal).visible);
    const auto scratch = open_window(manager);
    EXPECT_EQ(manager.state().window(scratch)->home_workspace, scratchpad_workspace);
    EXPECT_TRUE(manager.view(scratch).visible);
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), secondary);
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), scratch);
    ASSERT_TRUE(manager.select_workspace(second(8)));
    EXPECT_EQ(manager.state().output("left")->shown, scratchpad_workspace);
    // From the other monitor the toggle brings the scratchpad over.
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_window(), scratch);
    EXPECT_EQ(manager.state().output("left")->shown, 3U);
    EXPECT_EQ(manager.state().output("right")->shown, scratchpad_workspace);
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), secondary);
    EXPECT_EQ(manager.state().output("right")->shown, second(8));
    EXPECT_FALSE(manager.view(scratch).visible);
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), normal);
    EXPECT_EQ(manager.focused_output(), "left");
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), scratch);
    ASSERT_TRUE(manager.select_workspace(2));
    EXPECT_EQ(manager.state().output("left")->shown, 2U);
    EXPECT_FALSE(manager.view(scratch).visible);
    ASSERT_TRUE(manager.toggle_scratchpad());
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_workspace(), 2U);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, MovesTransientFamilyIntoScratchpadAndKeepsPinsNumbered) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    const auto sibling = open_window(manager);
    const auto keep_pinned = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(keep_pinned));
    const auto parent = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(parent));
    const auto dialog = open_window(manager, parent);
    ASSERT_TRUE(manager.move_to_scratchpad(dialog));
    EXPECT_EQ(manager.focused_window(), keep_pinned);
    EXPECT_FALSE(manager.view(parent).visible);
    EXPECT_FALSE(manager.view(dialog).visible);
    EXPECT_FALSE(manager.view(parent).pinned);
    EXPECT_EQ(manager.state().window(parent)->home_workspace, scratchpad_workspace);
    EXPECT_EQ(manager.state().window(dialog)->home_workspace, scratchpad_workspace);
    EXPECT_FALSE(manager.toggle_pin(parent));
    EXPECT_FALSE(manager.click(dialog));
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_GT(manager.view(dialog).stacking, manager.view(parent).stacking);
    EXPECT_FALSE(manager.view(keep_pinned).visible);
    EXPECT_FALSE(manager.view(sibling).visible);
    const auto geometry = manager.view(parent).geometry;
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_TRUE(manager.view(keep_pinned).visible);
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_EQ(manager.view(parent).geometry, geometry);
    ASSERT_TRUE(manager.move_to_workspace(dialog, second(8)));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_EQ(manager.state().window(parent)->home_workspace, second(8));
    EXPECT_EQ(manager.state().window(dialog)->home_workspace, second(8));
    EXPECT_EQ(manager.state().output("left")->shown, scratchpad_workspace);
    ASSERT_TRUE(manager.move_to_scratchpad(dialog));
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_EQ(manager.state().output("right")->shown, second(8));
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, KeepsScratchpadClientsWhenThePrimaryChangesOrDisconnects) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.select_workspace(8));
    const auto normal = open_window(manager);
    ASSERT_TRUE(manager.toggle_scratchpad());
    const auto scratch = open_window(manager);
    ASSERT_TRUE(manager.add_output("right", right, right));
    EXPECT_EQ(manager.primary_output(), "left");
    EXPECT_EQ(manager.focused_window(), scratch);
    EXPECT_EQ(manager.state().output("left")->shown, scratchpad_workspace);
    EXPECT_EQ(manager.state().output("right")->shown, second(1));
    // The primary only decides where windows of an unplugged monitor wait.
    ASSERT_TRUE(manager.set_primary_output("right"));
    EXPECT_EQ(manager.primary_output(), "right");
    EXPECT_EQ(manager.state().output("left")->shown, scratchpad_workspace);
    EXPECT_TRUE(manager.view(scratch).visible);
    EXPECT_EQ(manager.focused_window(), scratch);
    // Toggling on the other monitor brings the scratchpad over.
    ASSERT_TRUE(manager.focus_output("right"));
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.state().output("left")->shown, 8U);
    EXPECT_EQ(manager.state().output("right")->shown, scratchpad_workspace);
    EXPECT_EQ(manager.focused_window(), scratch);
    EXPECT_EQ(manager.window_output(scratch), "right");
    EXPECT_TRUE(manager.view(normal).visible);
    ASSERT_TRUE(manager.remove_output("right"));
    EXPECT_EQ(manager.primary_output(), "left");
    EXPECT_NE(manager.focused_workspace(), scratchpad_workspace);
    EXPECT_FALSE(manager.view(scratch).visible);
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), scratch);
    ASSERT_TRUE(manager.remove_output("left"));
    EXPECT_FALSE(manager.focused_output());
    EXPECT_FALSE(manager.toggle_scratchpad());
    EXPECT_FALSE(manager.view(scratch).visible);
    const auto unrelated = open_window(manager);
    EXPECT_NE(manager.state().window(unrelated)->home_workspace, scratchpad_workspace);
    ASSERT_TRUE(manager.add_output("right", right, right));
    EXPECT_NE(manager.focused_workspace(), scratchpad_workspace);
    EXPECT_FALSE(manager.view(scratch).visible);
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), scratch);
    EXPECT_TRUE(manager.state().window(scratch)->mapped);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, MovingAPinnedWindowFollowsAndFocusesItOverFullscreen) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto pinned = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(pinned));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.focus_output("right"));
    const auto destination = manager.focused_workspace();
    ASSERT_TRUE(destination);
    const auto fullscreen = open_window(manager);
    ASSERT_TRUE(manager.set_fullscreen(fullscreen, true));
    ASSERT_TRUE(manager.focus_output("left"));

    ASSERT_TRUE(manager.move_to_workspace(pinned, *destination));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_workspace(), destination);
    EXPECT_EQ(manager.focused_window(), pinned);
    EXPECT_TRUE(manager.view(pinned).visible);
    EXPECT_TRUE(manager.view(pinned).pinned);
    EXPECT_GT(manager.view(pinned).stacking, manager.view(fullscreen).stacking);

    ASSERT_TRUE(manager.click(fullscreen));
    EXPECT_FALSE(manager.view(pinned).visible);
}

TEST(WindowManager, FocusingAHiddenWindowShowsItsWorkspaceOnItsOwnOutput) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(3));
    const auto parent = open_window(manager);
    const auto dialog = open_window(manager, parent);
    ASSERT_TRUE(manager.select_workspace(2));
    const auto neighbour = open_window(manager);
    ASSERT_TRUE(manager.select_workspace(second(8)));
    const auto other = open_window(manager);
    ASSERT_FALSE(manager.view(parent).visible);

    ASSERT_TRUE(manager.focus_window(parent));
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_workspace(), 3U);
    EXPECT_EQ(manager.focused_window(), parent);
    EXPECT_TRUE(manager.view(parent).visible);
    EXPECT_FALSE(manager.view(neighbour).visible);
    EXPECT_EQ(manager.state().output("right")->shown, second(8));

    // An already visible window changes no workspace.
    ASSERT_TRUE(manager.focus_window(other));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_window(), other);
    EXPECT_EQ(manager.state().output("left")->shown, 3U);

    ASSERT_TRUE(manager.select_workspace(2));
    ASSERT_TRUE(manager.focus_window(dialog));
    EXPECT_EQ(manager.focused_workspace(), 3U);
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, FocusingAWindowCrossesTheScratchpadInBothDirections) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(3));
    const auto normal = open_window(manager);
    ASSERT_TRUE(manager.toggle_scratchpad());
    const auto scratch = open_window(manager);
    const auto recent = open_window(manager);
    ASSERT_TRUE(manager.toggle_scratchpad());
    ASSERT_TRUE(manager.select_workspace(second(8)));
    ASSERT_FALSE(manager.view(scratch).visible);

    // A hidden scratchpad opens on the focused monitor.
    ASSERT_TRUE(manager.focus_window(scratch));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_workspace(), scratchpad_workspace);
    EXPECT_EQ(manager.focused_window(), scratch);
    EXPECT_TRUE(manager.view(recent).visible);
    EXPECT_EQ(manager.state().output("left")->shown, 3U);
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_workspace(), second(8));

    ASSERT_TRUE(manager.focus_window(scratch));
    ASSERT_TRUE(manager.select_workspace(second(8)));
    ASSERT_TRUE(manager.focus_window(normal));
    EXPECT_EQ(manager.focused_workspace(), 3U);
    EXPECT_EQ(manager.focused_window(), normal);
    EXPECT_FALSE(manager.view(scratch).visible);
    // Leaving through a window still lets the next toggle open the scratchpad.
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_EQ(manager.focused_window(), scratch);
    EXPECT_EQ(manager.window_output(scratch), "left");
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, FocusingAPinnedWindowKeepsTheNumberedWorkspaceItFollows) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto pinned = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(pinned));
    ASSERT_TRUE(manager.select_workspace(4));
    const auto fullscreen = open_window(manager);
    ASSERT_TRUE(manager.focus_window(pinned));
    EXPECT_EQ(manager.focused_workspace(), 4U);

    ASSERT_TRUE(manager.set_fullscreen(fullscreen, true));
    ASSERT_TRUE(manager.click(fullscreen));
    ASSERT_FALSE(manager.view(pinned).visible);
    ASSERT_TRUE(manager.focus_window(pinned));
    EXPECT_EQ(manager.focused_workspace(), 4U);
    EXPECT_EQ(manager.focused_window(), pinned);
    EXPECT_TRUE(manager.view(pinned).visible);
    EXPECT_GT(manager.view(pinned).stacking, manager.view(fullscreen).stacking);

    ASSERT_TRUE(manager.toggle_scratchpad());
    ASSERT_FALSE(manager.view(pinned).visible);
    ASSERT_TRUE(manager.focus_window(pinned));
    EXPECT_EQ(manager.focused_workspace(), 4U);
    EXPECT_EQ(manager.focused_window(), pinned);

    // A fullscreen pinned window appears only on its home workspace.
    ASSERT_TRUE(manager.set_fullscreen(pinned, true));
    ASSERT_TRUE(manager.select_workspace(5));
    ASSERT_TRUE(manager.focus_window(pinned));
    EXPECT_EQ(manager.focused_workspace(), manager.state().window(pinned)->home_workspace);
    EXPECT_EQ(manager.focused_window(), pinned);
    EXPECT_TRUE(manager.view(pinned).visible);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, FocusingAWindowRaisesItOverFullscreenAndOtherFloats) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto first = open_window(manager);
    const auto second = open_window(manager);
    ASSERT_GT(manager.view(second).stacking, manager.view(first).stacking);
    ASSERT_TRUE(manager.focus_window(first));
    EXPECT_GT(manager.view(first).stacking, manager.view(second).stacking);

    ASSERT_TRUE(manager.set_fullscreen(second, true));
    ASSERT_TRUE(manager.click(second));
    ASSERT_FALSE(manager.click(first));
    ASSERT_TRUE(manager.focus_window(first));
    EXPECT_EQ(manager.focused_window(), first);
    EXPECT_TRUE(manager.view(first).visible);
    EXPECT_GT(manager.view(first).stacking, manager.view(second).stacking);
}

TEST(WindowManager, FocusingAWindowEndsAHeldCycleAndRejectsUnavailableWindows) {
    WindowManager manager;
    EXPECT_FALSE(manager.focus_window(1));
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto first = open_window(manager);
    const auto second = open_window(manager);
    const auto third = open_window(manager);
    ASSERT_TRUE(manager.cycle_focus(true));
    ASSERT_TRUE(manager.focus_cycle_active());
    ASSERT_TRUE(manager.focus_window(first));
    EXPECT_FALSE(manager.focus_cycle_active());
    EXPECT_EQ(manager.focused_window(), first);

    ASSERT_TRUE(manager.unmap_window(third));
    EXPECT_FALSE(manager.focus_window(third));
    EXPECT_FALSE(manager.focus_window(9999));
    EXPECT_EQ(manager.focused_window(), first);
    ASSERT_TRUE(manager.remove_output("left"));
    EXPECT_FALSE(manager.focus_window(second));
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, RemembersAttentionUntilTheWindowIsFocusedOrUnmapped) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto first = open_window(manager);
    const auto second = open_window(manager);
    const auto third = open_window(manager);
    ASSERT_TRUE(manager.request_attention(first));
    ASSERT_TRUE(manager.request_attention(second));
    EXPECT_TRUE(manager.window_flags(first).attention);
    ASSERT_TRUE(manager.focus_window(second));
    EXPECT_TRUE(manager.window_flags(first).attention);
    EXPECT_FALSE(manager.window_flags(second).attention);
    ASSERT_TRUE(manager.unmap_window(first));
    EXPECT_FALSE(manager.window_flags(first).attention);
    EXPECT_FALSE(manager.request_attention(first));
    EXPECT_FALSE(manager.request_attention(9999));
    EXPECT_FALSE(manager.window_flags(third).attention);
}

TEST(WindowManager, BackgroundMapDoesNotStealFocusAndRemapRetainsIdentity) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto workspace = manager.focused_workspace();
    ASSERT_TRUE(workspace);
    const auto foreground = open_window(manager);
    const auto background = manager.create_window();
    ASSERT_TRUE(background);
    EXPECT_FALSE(manager.map_window(*background, client));
    ASSERT_TRUE(manager.initialize_window(*background));
    ASSERT_TRUE(manager.select_workspace(4));
    const auto other = open_window(manager);
    ASSERT_TRUE(manager.map_window(*background, client));
    EXPECT_EQ(manager.focused_window(), other);
    EXPECT_FALSE(manager.view(*background).visible);

    ASSERT_TRUE(manager.select_workspace(*workspace));
    EXPECT_EQ(manager.focused_window(), foreground);
    ASSERT_TRUE(manager.click(*background));
    EXPECT_EQ(manager.focused_window(), background);
    const auto opening = manager.state().window(*background)->initial_mapping_seq;
    ASSERT_TRUE(manager.unmap_window(*background));
    EXPECT_EQ(manager.focused_window(), foreground);
    EXPECT_FALSE(manager.view(*background).visible);
    ASSERT_TRUE(manager.map_window(*background, client));
    EXPECT_EQ(manager.state().window(*background)->initial_mapping_seq, opening);
    EXPECT_EQ(manager.focused_window(), background);
    ASSERT_TRUE(manager.destroy_window(*background));
    EXPECT_EQ(manager.focused_window(), foreground);
    EXPECT_FALSE(manager.state().window(*background));
    EXPECT_FALSE(manager.unmap_window(*background));
    EXPECT_FALSE(manager.click(*background));
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, KeepsHeldMruStableAndSkipsUnmappedWindows) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto first = open_window(manager);
    const auto second = open_window(manager);
    const auto third = open_window(manager);

    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), second);
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), first);
    ASSERT_TRUE(manager.unmap_window(third));
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), second);
    manager.finish_focus_cycle();
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), first);
    ASSERT_TRUE(manager.select_workspace(9));
    EXPECT_FALSE(manager.cycle_focus(false));
    EXPECT_FALSE(manager.focused_window());
}

TEST(WindowManager, CyclesSeatHistoryAcrossDisplayedWorkspacesWithoutChangingThem) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(2));
    const auto background = open_window(manager);
    ASSERT_TRUE(manager.select_workspace(1));
    const auto a = open_window(manager);
    const auto b = open_window(manager);
    ASSERT_TRUE(manager.focus_output("right"));
    const auto c = open_window(manager);
    const auto d = open_window(manager);
    ASSERT_TRUE(manager.click(a));

    for (const auto &[id, output] : {std::pair{d, "right"},
                                     {c, "right"},
                                     {b, "left"},
                                     {a, "left"},
                                     {d, "right"},
                                     {c, "right"}}) {
        ASSERT_TRUE(manager.cycle_focus(true));
        ASSERT_TRUE(manager.move_background_window(background, second(8)));
        EXPECT_EQ(manager.focused_window(), id);
        EXPECT_EQ(manager.focused_output(), output);
        EXPECT_EQ(manager.state().output("left")->shown, 1U);
        EXPECT_EQ(manager.state().output("right")->shown, second(1));
    }
    manager.finish_focus_cycle();
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), a);
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), c);

    ASSERT_TRUE(manager.focus_output("left"));
    EXPECT_EQ(manager.focused_window(), a);
    ASSERT_TRUE(manager.focus_output("right"));
    EXPECT_EQ(manager.focused_window(), c);
}

TEST(WindowManager, RevalidatesHeldCycleAfterMapUnmapAndOutputRemoval) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    const auto a = open_window(manager);
    const auto b = open_window(manager);
    ASSERT_TRUE(manager.focus_output("right"));
    ASSERT_TRUE(manager.select_workspace(second(2)));
    const auto c = open_window(manager);
    const auto d = open_window(manager);
    ASSERT_TRUE(manager.click(a));

    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), d);
    ASSERT_TRUE(manager.unmap_window(c));
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), b);
    const auto newcomer = open_window(manager);
    // d waits on the primary's hidden workspace 2.
    ASSERT_TRUE(manager.remove_output("right"));
    EXPECT_FALSE(manager.view(d).visible);
    EXPECT_EQ(manager.state().window(d)->home_workspace, 2U);
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), a);
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), b);
    manager.finish_focus_cycle();
    ASSERT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), a);
    EXPECT_TRUE(manager.view(newcomer).visible);
}

TEST(WindowManager, CyclesAFloatingPinAndFullscreenDialogsAcrossOutputs) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    const auto pinned = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(pinned));
    ASSERT_TRUE(manager.select_workspace(3));
    const auto ordinary = open_window(manager);
    ASSERT_TRUE(manager.focus_output("right"));
    const auto fullscreen = open_window(manager);
    ASSERT_TRUE(manager.set_fullscreen(fullscreen, true));
    const auto dialog = open_window(manager, fullscreen);
    ASSERT_TRUE(manager.click(ordinary));
    for (const auto id : {dialog, fullscreen, pinned, ordinary}) {
        ASSERT_TRUE(manager.cycle_focus(true));
        EXPECT_EQ(manager.focused_window(), id);
    }
    EXPECT_TRUE(manager.view(fullscreen).fullscreen);
    EXPECT_EQ(manager.state().output("left")->shown, 3U);
    EXPECT_EQ(manager.state().output("right")->shown, second(1));
}

TEST(WindowManager, CyclesVisibleClientsWithoutHistoryInWindowIdOrder) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    const auto first = manager.create_window();
    const auto second = manager.create_window();
    ASSERT_TRUE(first && second);
    ASSERT_TRUE(manager.focus_output("right"));
    EXPECT_FALSE(manager.cycle_focus(false));
    ASSERT_TRUE(manager.initialize_window(*second));
    ASSERT_TRUE(manager.map_window(*second, client));
    ASSERT_TRUE(manager.initialize_window(*first));
    ASSERT_TRUE(manager.map_window(*first, client));
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), first);
    EXPECT_EQ(manager.focused_output(), "left");
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), second);
    manager.finish_focus_cycle();
    ASSERT_TRUE(manager.unmap_window(*first));
    EXPECT_FALSE(manager.cycle_focus(false));
}

TEST(WindowManager, FocusRevealsATileWithoutChangingMaximizedOrTiledGeometry) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, usable, true));
    const auto tile = open_window(manager);
    const auto browser = open_window(manager);
    const auto tile_geometry = manager.view(tile).geometry;
    ASSERT_TRUE(manager.set_maximized(browser, true));
    ASSERT_GT(manager.view(browser).stacking, manager.view(tile).stacking);

    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), tile);
    EXPECT_GT(manager.view(tile).stacking, manager.view(browser).stacking);
    EXPECT_EQ(manager.view(tile).geometry, tile_geometry);
    EXPECT_EQ(manager.view(browser).geometry, maximized);
    EXPECT_TRUE(manager.view(browser).maximized);

    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), browser);
    EXPECT_GT(manager.view(browser).stacking, manager.view(tile).stacking);
    EXPECT_EQ(manager.view(tile).geometry, tile_geometry);
    EXPECT_TRUE(manager.view(browser).maximized);
}

TEST(WindowManager, DirectionalFocusWrapsInTheCurrentWorkspace) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto a = open_window(manager);
    const auto b = open_window(manager);
    const auto c = open_window(manager);
    ASSERT_TRUE(manager.focus_direction(Direction::right));
    EXPECT_EQ(manager.focused_window(), a);
    ASSERT_TRUE(manager.focus_direction(Direction::right));
    EXPECT_EQ(manager.focused_window(), b);
    ASSERT_TRUE(manager.focus_direction(Direction::left));
    EXPECT_EQ(manager.focused_window(), a);
    ASSERT_TRUE(manager.focus_direction(Direction::left));
    EXPECT_EQ(manager.focused_window(), c);
    EXPECT_EQ(manager.focused_output(), "left");
}

TEST(WindowManager, KeyboardCycleRaisesTheSelectedFloatAndFocusLowersFloatsBelowTiles) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto a = open_window(manager);
    ASSERT_TRUE(manager.toggle_tiling(a));
    const auto b = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(b));
    const auto c = open_window(manager);
    EXPECT_LT(manager.view(a).stacking, manager.view(c).stacking);
    EXPECT_LT(manager.view(b).stacking, manager.view(c).stacking);
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), b);
    EXPECT_GT(manager.view(b).stacking, manager.view(a).stacking);
    ASSERT_TRUE(manager.cycle_focus(true));
    EXPECT_EQ(manager.focused_window(), a);
    EXPECT_GT(manager.view(a).stacking, manager.view(b).stacking);
}

TEST(WindowManager, KeyboardNavigationAndUnpinFollowVisiblePinnedWindows) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    const auto pinned = open_window(manager);
    ASSERT_TRUE(manager.toggle_pin(pinned));
    const auto home = manager.focused_workspace().value();
    ASSERT_TRUE(manager.select_workspace(3));
    const auto tile = open_window(manager);
    EXPECT_TRUE(manager.focus_direction(Direction::left));
    EXPECT_EQ(manager.focused_window(), pinned);
    ASSERT_TRUE(manager.click(pinned));
    EXPECT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), tile);
    ASSERT_TRUE(manager.click(tile));
    EXPECT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_window(), pinned);
    ASSERT_TRUE(manager.click(pinned));
    ASSERT_TRUE(manager.toggle_pin(pinned));
    EXPECT_EQ(manager.state().window(pinned)->home_workspace, 3U);
    EXPECT_FALSE(manager.state().workspace(home)->windows.contains(pinned));
    EXPECT_TRUE(manager.view(pinned).tiled);
    EXPECT_TRUE(manager.view(pinned).visible);
    EXPECT_EQ(manager.focused_window(), pinned);
    ASSERT_TRUE(manager.focus_output("right"));
    EXPECT_TRUE(manager.cycle_focus(false));
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_window(), pinned);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, FloatingRaiseAndLayeredGeometryRestore) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, usable, true));
    const auto a = open_window(manager);
    const auto b = open_window(manager);
    const auto original = manager.view(a).geometry;
    ASSERT_LT(manager.view(a).stacking, manager.view(b).stacking);
    ASSERT_TRUE(manager.click(a));
    EXPECT_GT(manager.view(a).stacking, manager.view(b).stacking);
    ASSERT_TRUE(manager.set_maximized(a, true));
    EXPECT_EQ(manager.view(a).geometry, maximized);
    ASSERT_TRUE(manager.commit_geometry(a, maximized));
    ASSERT_TRUE(manager.set_fullscreen(a, true));
    EXPECT_EQ(manager.view(a).geometry, left);
    EXPECT_TRUE(manager.view(a).maximized);
    ASSERT_TRUE(manager.commit_geometry(a, left));
    ASSERT_TRUE(manager.set_fullscreen(a, false));
    EXPECT_EQ(manager.view(a).geometry, maximized);
    ASSERT_TRUE(manager.set_maximized(a, false));
    EXPECT_EQ(manager.view(a).geometry, original);
    EXPECT_FALSE(manager.view(a).fullscreen);
}

TEST(WindowManager, InitialFullscreenDoesNotSaveItsBoundsAsOrdinaryGeometry) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, usable));
    const auto id = manager.create_window();
    ASSERT_TRUE(id);
    ASSERT_TRUE(manager.set_fullscreen(*id, true));
    EXPECT_EQ(manager.view(*id).geometry, left);
    ASSERT_TRUE(manager.initialize_window(*id));
    ASSERT_TRUE(manager.map_window(*id, left));
    ASSERT_TRUE(manager.set_fullscreen(*id, false));
    EXPECT_EQ(manager.view(*id).geometry.width, 0);
    ASSERT_TRUE(manager.commit_geometry(*id, client));
    EXPECT_EQ(manager.view(*id).geometry.width, client.width);
    EXPECT_EQ(manager.view(*id).geometry.height, client.height);
}

TEST(WindowManager, MaximizedBorderFitsWithinTheWorkAreaWithZeroOuterGap) {
    Config config;
    config.window.gaps_outer = 0;
    config.window.border_width = 4;
    WindowManager manager(config);
    ASSERT_TRUE(manager.add_output("left", left, usable));
    const auto id = open_window(manager);

    ASSERT_TRUE(manager.set_maximized(id, true));
    EXPECT_EQ(manager.view(id).geometry, (WindowRect{12, 36, 976, 652}));
    EXPECT_EQ(manager.view(id).border_width, 4);

    ASSERT_TRUE(manager.set_fullscreen(id, true));
    EXPECT_EQ(manager.view(id).geometry, left);
    EXPECT_EQ(manager.view(id).border_width, 0);

    ASSERT_TRUE(manager.set_fullscreen(id, false));
    EXPECT_EQ(manager.view(id).geometry, (WindowRect{12, 36, 976, 652}));
    EXPECT_EQ(manager.view(id).border_width, 4);
}

TEST(WindowManager, NewlyFocusedOrdinaryWindowIsVisibleAboveFullscreen) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, usable));
    const auto fullscreen = open_window(manager);
    ASSERT_TRUE(manager.set_fullscreen(fullscreen, true));
    const auto dialog = open_window(manager, fullscreen);
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_GT(manager.view(dialog).stacking, manager.view(fullscreen).stacking);
    const auto ordinary = open_window(manager);
    EXPECT_EQ(manager.focused_window(), ordinary);
    EXPECT_GT(manager.view(ordinary).stacking, manager.view(fullscreen).stacking);
    EXPECT_TRUE(manager.view(fullscreen).fullscreen);
    ASSERT_TRUE(manager.destroy_window(ordinary));
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_GT(manager.view(dialog).stacking, manager.view(fullscreen).stacking);
}

TEST(WindowManager, PinRetainsOneHomeAndRecoversPriorTiling) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.add_output("right", right, right));
    const auto right_home = manager.state().output("right")->shown;
    ASSERT_TRUE(right_home);
    const auto home = manager.focused_workspace();
    ASSERT_TRUE(home);
    const auto pinned = open_window(manager);
    ASSERT_TRUE(manager.view(pinned).tiled);
    ASSERT_TRUE(manager.toggle_pin(pinned));
    EXPECT_TRUE(manager.view(pinned).pinned);
    EXPECT_FALSE(manager.view(pinned).tiled);
    ASSERT_TRUE(manager.select_workspace(4));
    EXPECT_TRUE(manager.view(pinned).visible);
    EXPECT_EQ(manager.window_output(pinned), "left");
    EXPECT_EQ(manager.state().window(pinned)->home_workspace, *home);
    EXPECT_FALSE(manager.state().workspace(4)->windows.contains(pinned));

    const auto fullscreen = open_window(manager);
    ASSERT_TRUE(manager.set_fullscreen(fullscreen, true));
    EXPECT_FALSE(manager.view(pinned).visible);
    ASSERT_TRUE(manager.set_fullscreen(fullscreen, false));
    EXPECT_TRUE(manager.view(pinned).visible);
    ASSERT_TRUE(manager.move_to_workspace(pinned, *right_home));
    EXPECT_EQ(manager.window_output(pinned), "right");
    ASSERT_TRUE(manager.toggle_pin(pinned));
    EXPECT_FALSE(manager.view(pinned).pinned);
    EXPECT_TRUE(manager.view(pinned).tiled);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, DialogsRemainRelativeAndBackgroundDialogsDoNotTakeFocus) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    const auto parent = open_window(manager, {}, {0, 0, 500, 400});
    const auto foreground = open_window(manager);
    const auto dialog = open_window(manager, parent, {0, 0, 100, 80});
    EXPECT_EQ(manager.focused_window(), foreground);
    const auto parent_geometry = manager.view(parent).geometry;
    const auto dialog_geometry = manager.view(dialog).geometry;
    EXPECT_EQ(dialog_geometry.x, parent_geometry.x + 200);
    EXPECT_EQ(dialog_geometry.y, parent_geometry.y + 160);
    ASSERT_TRUE(manager.move_window_by(dialog, 12, -13));
    ASSERT_TRUE(manager.move_window_by(parent, 20, 10));
    EXPECT_EQ(manager.view(dialog).geometry.x, dialog_geometry.x + 32);
    EXPECT_EQ(manager.view(dialog).geometry.y, dialog_geometry.y - 3);
    ASSERT_TRUE(manager.click(parent));
    EXPECT_GT(manager.view(dialog).stacking, manager.view(parent).stacking);
    EXPECT_FALSE(manager.set_parent(parent, dialog));
    ASSERT_TRUE(manager.move_to_workspace(parent, 7));
    EXPECT_EQ(manager.state().window(dialog)->home_workspace, 7U);
    EXPECT_TRUE(manager.view(dialog).visible);
    ASSERT_TRUE(manager.destroy_window(parent));
    EXPECT_TRUE(manager.state().window(dialog));
    EXPECT_TRUE(manager.view(dialog).visible);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, FocusComputesStackingSeparatelyForEachOutput) {
    for (const auto layout : {Layout::dwindle, Layout::scrolling}) {
        SCOPED_TRACE(static_cast<int>(layout));
        auto config = default_config();
        config.window.layout = layout;
        WindowManager manager(config);
        ASSERT_TRUE(manager.add_output("left", left, left, true));
        ASSERT_TRUE(manager.add_output("right", right, right));
        const auto left_tile = open_window(manager);
        const auto left_float = open_window(manager);
        ASSERT_TRUE(manager.toggle_tiling(left_float));
        const auto left_dialog = open_window(manager, left_float);
        ASSERT_TRUE(manager.click(left_tile));
        EXPECT_GT(manager.view(left_tile).stacking, manager.view(left_dialog).stacking);
        EXPECT_GT(manager.view(left_dialog).stacking, manager.view(left_float).stacking);

        ASSERT_TRUE(manager.focus_output("right"));
        const auto right_tile = open_window(manager);
        const auto right_float = open_window(manager);
        ASSERT_TRUE(manager.toggle_tiling(right_float));
        EXPECT_GT(manager.view(right_float).stacking, manager.view(right_tile).stacking);
        EXPECT_GT(manager.view(left_tile).stacking, manager.view(left_dialog).stacking);

        ASSERT_TRUE(manager.click(left_dialog));
        EXPECT_GT(manager.view(left_float).stacking, manager.view(left_tile).stacking);
        EXPECT_GT(manager.view(left_dialog).stacking, manager.view(left_float).stacking);
        EXPECT_GT(manager.view(right_float).stacking, manager.view(right_tile).stacking);
    }
}

TEST(WindowManager, AlwaysOnTopFollowsWorkspaceVisibilityAndCanCombineWithPinning) {
    WindowManager manager(false);
    ASSERT_TRUE(manager.add_output("left", left, usable));
    const auto overlay = open_window(manager);
    const auto dialog = open_window(manager, overlay);
    ASSERT_TRUE(manager.toggle_always_on_top(overlay));
    EXPECT_TRUE(manager.window_flags(overlay).always_on_top);
    EXPECT_FALSE(manager.window_flags(overlay).pinned);
    ASSERT_TRUE(manager.select_workspace(3));
    EXPECT_FALSE(manager.view(overlay).visible);
    EXPECT_FALSE(manager.view(dialog).visible);

    ASSERT_TRUE(manager.toggle_pin(overlay));
    const auto fullscreen = open_window(manager);
    ASSERT_TRUE(manager.set_fullscreen(fullscreen, true));
    EXPECT_EQ(manager.focused_window(), fullscreen);
    EXPECT_TRUE(manager.view(overlay).visible);
    EXPECT_TRUE(manager.view(dialog).visible);
    EXPECT_GT(manager.view(overlay).stacking, manager.view(fullscreen).stacking);
    EXPECT_GT(manager.view(dialog).stacking, manager.view(overlay).stacking);
    ASSERT_TRUE(manager.click(dialog));
    EXPECT_EQ(manager.focused_window(), dialog);
    EXPECT_TRUE(manager.has_fullscreen("left"));

    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_FALSE(manager.view(overlay).visible);
    const auto scratch = open_window(manager);
    ASSERT_TRUE(manager.toggle_always_on_top(scratch));
    EXPECT_TRUE(manager.view(scratch).visible);
    ASSERT_TRUE(manager.toggle_scratchpad());
    EXPECT_FALSE(manager.view(scratch).visible);
    EXPECT_TRUE(manager.view(overlay).visible);
    ASSERT_TRUE(manager.click(fullscreen));
    ASSERT_TRUE(manager.toggle_always_on_top(overlay));
    EXPECT_EQ(manager.focused_window(), fullscreen);
    EXPECT_FALSE(manager.view(overlay).visible);
    EXPECT_FALSE(manager.view(dialog).visible);
}

TEST(WindowManager, ZeroOutputsPreserveExistingAndNewClients) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, usable, true));
    const auto initial = manager.focused_workspace();
    ASSERT_TRUE(initial);
    const auto existing = open_window(manager);
    ASSERT_TRUE(manager.remove_output("left"));
    EXPECT_FALSE(manager.focused_output());
    EXPECT_FALSE(manager.focused_window());
    EXPECT_FALSE(manager.view(existing).visible);
    EXPECT_TRUE(manager.state().window(existing)->mapped);
    const auto during_loss = open_window(manager);
    EXPECT_TRUE(manager.state().window(during_loss)->mapped);
    ASSERT_TRUE(manager.add_output("left", left, usable, true));
    EXPECT_EQ(manager.focused_workspace(), initial);
    EXPECT_EQ(manager.focused_window(), existing);
    EXPECT_TRUE(manager.view(existing).visible);
    EXPECT_TRUE(manager.view(during_loss).visible);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, UnpluggedMonitorsWindowsWaitOnThePrimaryAndGoBack) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.select_workspace(4));
    const auto primary_window = open_window(manager);
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(second(4)));
    const auto waiting = open_window(manager);
    ASSERT_TRUE(manager.select_workspace(second(8)));
    const auto moved = open_window(manager);
    const auto dialog = open_window(manager, moved);

    // The windows join the same numbers on the primary.
    ASSERT_TRUE(manager.remove_output("right"));
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_workspace(), 4U);
    EXPECT_EQ(manager.state().window(waiting)->home_workspace, 4U);
    EXPECT_EQ(manager.state().window(moved)->home_workspace, 8U);
    EXPECT_EQ(manager.state().window(dialog)->home_workspace, 8U);
    EXPECT_TRUE(manager.view(waiting).visible);
    EXPECT_TRUE(manager.view(primary_window).visible);
    EXPECT_FALSE(manager.workspace_output(second(8)));
    EXPECT_EQ(manager.workspace_owner(second(8)), "right");
    // A window moved meanwhile stays where it was put.
    ASSERT_TRUE(manager.move_to_workspace(waiting, 2));

    // The same monitor takes its windows back and shows what it showed.
    ASSERT_TRUE(manager.add_output("right", right, right));
    EXPECT_EQ(manager.state().output("right")->shown, second(8));
    EXPECT_EQ(manager.state().window(moved)->home_workspace, second(8));
    EXPECT_EQ(manager.state().window(dialog)->home_workspace, second(8));
    EXPECT_EQ(manager.state().window(waiting)->home_workspace, 2U);
    EXPECT_EQ(manager.state().window(primary_window)->home_workspace, 4U);
    EXPECT_GE(manager.view(moved).geometry.x, right.x);

    // Another monitor gets new workspaces of its own.
    ASSERT_TRUE(manager.remove_output("right"));
    ASSERT_TRUE(manager.add_output("replacement", right, right));
    EXPECT_EQ(manager.workspace_on("replacement", 1), slot_workspace(2, 1));
    EXPECT_EQ(manager.state().output("replacement")->shown, slot_workspace(2, 1));
    EXPECT_EQ(manager.state().window(moved)->home_workspace, 8U);
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, WindowsWithoutAnyMonitorGoToTheNextOne) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left, true));
    ASSERT_TRUE(manager.select_workspace(3));
    const auto window = open_window(manager);
    ASSERT_TRUE(manager.remove_output("left"));
    EXPECT_FALSE(manager.focused_output());
    const auto opened = open_window(manager);
    EXPECT_EQ(manager.state().window(opened)->home_workspace, 3U);

    // A different monitor shows the same number with both windows.
    ASSERT_TRUE(manager.add_output("right", right, right));
    EXPECT_EQ(manager.focused_workspace(), second(3));
    EXPECT_EQ(manager.state().window(window)->home_workspace, second(3));
    EXPECT_EQ(manager.state().window(opened)->home_workspace, second(3));
    EXPECT_TRUE(manager.view(window).visible);
    // They go home when their own monitor is back.
    ASSERT_TRUE(manager.add_output("left", left, left));
    EXPECT_EQ(manager.state().window(window)->home_workspace, 3U);
    EXPECT_EQ(manager.state().window(opened)->home_workspace, 3U);
    EXPECT_EQ(manager.state().output("left")->shown, 3U);
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, FindsMonitorsByDirectionAndOrderAndMovesWindowsThere) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.add_output("left", left, left));
    ASSERT_TRUE(manager.focus_output("left"));
    EXPECT_EQ(manager.output_in(Direction::right), "right");
    EXPECT_FALSE(manager.output_in(Direction::left));
    EXPECT_FALSE(manager.output_in(Direction::up));
    EXPECT_EQ(manager.next_output(1), "right");
    EXPECT_EQ(manager.next_output(-1), "right");
    ASSERT_TRUE(manager.focus_output("right"));
    EXPECT_EQ(manager.output_in(Direction::left), "left");
    EXPECT_EQ(manager.next_output(1), "left");

    // Each monitor keeps its own number 3.
    ASSERT_TRUE(manager.select_workspace(*manager.workspace_on("right", 3)));
    ASSERT_TRUE(manager.focus_output("left"));
    ASSERT_TRUE(manager.select_workspace(*manager.workspace_on("left", 5)));
    const auto window = open_window(manager);
    ASSERT_TRUE(manager.move_to_output(window, "right"));
    EXPECT_EQ(manager.state().window(window)->home_workspace, manager.workspace_on("right", 3));
    EXPECT_EQ(manager.focused_output(), "right");
    EXPECT_EQ(manager.focused_window(), window);
    EXPECT_EQ(manager.state().output("left")->shown, manager.workspace_on("left", 5));
    EXPECT_FALSE(manager.move_to_output(window, "missing"));
    EXPECT_TRUE(manager.state().valid());
}

TEST(WindowManager, ParentFollowsTheDialogUntilTheParentIsDestroyed) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left));
    const auto first = open_window(manager);
    const auto second = open_window(manager);
    const auto dialog = open_window(manager, first);
    EXPECT_EQ(manager.parent(dialog), first);
    EXPECT_EQ(manager.parent(first), std::nullopt);
    EXPECT_EQ(manager.parent(9999), std::nullopt);
    ASSERT_TRUE(manager.set_parent(dialog, second));
    EXPECT_EQ(manager.parent(dialog), second);
    ASSERT_TRUE(manager.destroy_window(second));
    EXPECT_EQ(manager.parent(dialog), std::nullopt);
}

TEST(WindowManager, PrimaryChangeKeepsEveryMonitorsWorkspacesAndWindows) {
    WindowManager manager;
    ASSERT_TRUE(manager.add_output("left", left, left));
    ASSERT_TRUE(manager.add_output("right", right, right));
    ASSERT_TRUE(manager.select_workspace(second(8)));
    const auto secondary_window = open_window(manager);
    ASSERT_TRUE(manager.select_workspace(4));
    const auto primary_window = open_window(manager);

    ASSERT_TRUE(manager.set_primary_output("right"));
    EXPECT_EQ(manager.primary_output(), "right");
    EXPECT_EQ(manager.state().output("left")->shown, 4U);
    EXPECT_EQ(manager.state().output("right")->shown, second(8));
    EXPECT_EQ(manager.focused_output(), "left");
    EXPECT_EQ(manager.focused_window(), primary_window);
    EXPECT_EQ(manager.state().window(primary_window)->home_workspace, 4U);
    EXPECT_EQ(manager.state().window(secondary_window)->home_workspace, second(8));
    EXPECT_LT(manager.view(primary_window).geometry.x, right.x);
    EXPECT_GE(manager.view(secondary_window).geometry.x, right.x);
    EXPECT_FALSE(manager.set_primary_output("right"));
    EXPECT_TRUE(manager.state().valid());
}

} // namespace
} // namespace seaside
