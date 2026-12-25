#include "workspace_list.hpp"

#include "desktop.hpp"
#include "wayland_listener.hpp"
#include "wlr_compat.hpp"

#include <algorithm>
#include <array>
#include <new>
#include <string>

extern "C" {
#include <wlr/types/wlr_ext_workspace_v1.h>
}

namespace seaside {

struct WorkspaceListState {
    WorkspaceListState(Desktop &desktop, wlr_ext_workspace_manager_v1 *manager,
                       std::function<bool()> accepts_requests) noexcept
        : desktop(desktop), accepts_requests(std::move(accepts_requests)), manager(manager) {
        commit.connect(manager->events.commit, *this, on_commit);
        manager_destroy.connect(manager->events.destroy, *this, on_manager_destroy);
    }
    ~WorkspaceListState() { detach(); }
    WorkspaceListState(const WorkspaceListState &) = delete;
    WorkspaceListState &operator=(const WorkspaceListState &) = delete;

    static void on_commit(wl_listener *listener, void *data) noexcept {
        const auto &state = Listener<WorkspaceListState>::from(listener);
        const auto *event = static_cast<wlr_ext_workspace_v1_commit_event *>(data);
        wlr_ext_workspace_v1_request *request;
        wl_list_for_each(request, event->requests, link) {
            // The ten workspaces are fixed, so activating one is all there is.
            if (request->type == WLR_EXT_WORKSPACE_V1_REQUEST_ACTIVATE &&
                state.accepts_requests()) {
                state.activate(request->activate.workspace);
            }
        }
    }
    static void on_manager_destroy(wl_listener *listener, void *) noexcept {
        Listener<WorkspaceListState>::from(listener).detach();
    }

    bool create_workspaces() {
        for (WorkspaceId id = 1; id <= workspace_count; ++id) {
            const auto number = std::to_string(id);
            auto *workspace = wlr_ext_workspace_handle_v1_create(
                manager, number.c_str(), EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE);
            if (!workspace) {
                return false;
            }
            workspaces[id - 1] = workspace;
            wlr_ext_workspace_handle_v1_set_name(workspace, number.c_str());
            // Sorted as text, 10 comes before 2.
            wlr_ext_workspace_handle_v1_set_coordinates(workspace, &id, 1);
        }
        return true;
    }

    void activate(const wlr_ext_workspace_handle_v1 *workspace) const noexcept {
        const auto found = std::ranges::find(workspaces, workspace);
        if (workspace && found != workspaces.end()) {
            Action action{};
            action.kind = ActionKind::workspace;
            action.argument = static_cast<int>(found - workspaces.begin()) + 1;
            (void)desktop.dispatch(action);
        }
    }

    // Null without a monitor.
    wlr_ext_workspace_group_handle_v1 *group_on(wlr_output *output) const noexcept {
        if (!output) {
            return nullptr;
        }
        wlr_ext_workspace_group_handle_v1 *group;
        wl_list_for_each(group, &manager->groups, link) {
            if (group->data == output) {
                return group;
            }
        }
        group = wlr_ext_workspace_group_handle_v1_create(manager, 0);
        if (group) {
            group->data = output;
        }
        return group;
    }

    void remove_empty_groups() const noexcept {
        wlr_ext_workspace_group_handle_v1 *group, *next;
        wl_list_for_each_safe(group, next, &manager->groups, link) {
            if (std::ranges::none_of(workspaces, [&](const auto *workspace) {
                    return workspace && workspace->group == group;
                })) {
                wlr_ext_workspace_group_handle_v1_destroy(group);
            }
        }
    }

    // The display owns the manager and can go first.
    void detach() noexcept {
        if (manager) {
            for (auto &workspace : workspaces) {
                wlr_ext_workspace_handle_v1_destroy(std::exchange(workspace, nullptr));
            }
            remove_empty_groups();
            wl_list_remove(&commit.listener.link);
            wl_list_remove(&manager_destroy.listener.link);
            manager = nullptr;
        }
    }

    Desktop &desktop;
    std::function<bool()> accepts_requests;
    wlr_ext_workspace_manager_v1 *manager;
    // Workspace 1 comes first.
    std::array<wlr_ext_workspace_handle_v1 *, workspace_count> workspaces{};
    Listener<WorkspaceListState> commit, manager_destroy;
};

WorkspaceList::WorkspaceList(std::unique_ptr<WorkspaceListState> state) noexcept
    : state_(std::move(state)) {}

WorkspaceList::~WorkspaceList() noexcept = default;

std::unique_ptr<WorkspaceList>
WorkspaceList::create(wl_display *display, Desktop &desktop,
                      std::function<bool()> accepts_requests) noexcept try {
    auto *manager = wlr_ext_workspace_manager_v1_create(display, 1);
    if (!manager) {
        return nullptr;
    }
    auto list = std::unique_ptr<WorkspaceList>(new WorkspaceList(
        std::make_unique<WorkspaceListState>(desktop, manager, std::move(accepts_requests))));
    if (!list->state_->create_workspaces()) {
        return nullptr;
    }
    list->sync();
    return list;
} catch (...) {
    return nullptr;
}

void WorkspaceList::sync() noexcept {
    if (!state_->manager) {
        return;
    }
    const auto &desktop = state_->desktop;
    const auto &windows = desktop.windows();
    std::array<bool, workspace_count> urgent{};
    for (const auto &[id, window] : windows.state().windows()) {
        if (window.mapped && window.home_workspace != scratchpad_workspace &&
            windows.window_flags(id).attention) {
            urgent[window.home_workspace - 1] = true;
        }
    }
    for (WorkspaceId id = 1; id <= workspace_count; ++id) {
        auto *workspace = state_->workspaces[id - 1];
        auto *output = desktop.workspace_output_handle(id);
        auto *group = state_->group_on(output);
        if (group) {
            wlr_ext_workspace_group_handle_v1_output_enter(group, output);
        }
        wlr_ext_workspace_handle_v1_set_group(workspace, group);
        wlr_ext_workspace_handle_v1_set_active(workspace, windows.workspace_visible(id));
        wlr_ext_workspace_handle_v1_set_urgent(workspace, urgent[id - 1]);
    }
    // Only now, so no workspace is ever left in a removed group.
    state_->remove_empty_groups();
}

} // namespace seaside
