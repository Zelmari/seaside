#include "workspace_list.hpp"

#include "desktop.hpp"
#include "wayland_listener.hpp"
#include "wlr_compat.hpp"

#include <algorithm>
#include <map>
#include <new>
#include <set>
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

    // A monitor's workspaces exist while it is plugged in. Bars sort them by
    // their coordinate, since 10 comes before 2 as text.
    wlr_ext_workspace_handle_v1 *handle_for(WorkspaceId id) {
        if (const auto found = workspaces.find(id); found != workspaces.end()) {
            return found->second;
        }
        const auto number = workspace_number(id);
        const auto name = std::to_string(number);
        // Unique, and the plain number on the first monitor as before.
        const auto stable = std::to_string(id);
        auto *workspace = wlr_ext_workspace_handle_v1_create(
            manager, stable.c_str(), EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE);
        if (!workspace) {
            return nullptr;
        }
        workspaces.emplace(id, workspace);
        wlr_ext_workspace_handle_v1_set_name(workspace, name.c_str());
        wlr_ext_workspace_handle_v1_set_coordinates(workspace, &number, 1);
        return workspace;
    }

    void activate(const wlr_ext_workspace_handle_v1 *workspace) const noexcept {
        const auto found =
            std::ranges::find(workspaces, workspace, &decltype(workspaces)::value_type::second);
        if (!workspace || found == workspaces.end()) {
            return;
        }
        const auto owner = desktop.windows().workspace_owner(found->first);
        if (!owner) {
            return;
        }
        try {
            Action action{};
            action.kind = ActionKind::workspace;
            action.argument = workspace_number(found->first);
            action.text = std::string(*owner);
            (void)desktop.dispatch(action);
        } catch (...) {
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
            if (std::ranges::none_of(workspaces, [&](const auto &workspace) {
                    return workspace.second->group == group;
                })) {
                wlr_ext_workspace_group_handle_v1_destroy(group);
            }
        }
    }

    // The display owns the manager and can go first.
    void detach() noexcept {
        if (manager) {
            for (const auto &[id, workspace] : workspaces) {
                wlr_ext_workspace_handle_v1_destroy(workspace);
            }
            workspaces.clear();
            remove_empty_groups();
            wl_list_remove(&commit.listener.link);
            wl_list_remove(&manager_destroy.listener.link);
            manager = nullptr;
        }
    }

    Desktop &desktop;
    std::function<bool()> accepts_requests;
    wlr_ext_workspace_manager_v1 *manager;
    std::map<WorkspaceId, wlr_ext_workspace_handle_v1 *> workspaces;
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
    list->sync();
    return list;
} catch (...) {
    return nullptr;
}

void WorkspaceList::sync() noexcept try {
    if (!state_->manager) {
        return;
    }
    const auto &desktop = state_->desktop;
    const auto &windows = desktop.windows();
    std::set<WorkspaceId> urgent;
    for (const auto &[id, window] : windows.state().windows()) {
        if (window.mapped && window.home_workspace != scratchpad_workspace &&
            windows.window_flags(id).attention) {
            urgent.insert(window.home_workspace);
        }
    }
    for (const auto &[id, workspace] : windows.state().workspaces()) {
        auto *output = desktop.workspace_output_handle(id);
        const auto owner = windows.workspace_owner(id);
        if (!output || !owner) {
            // Gone with its monitor, which takes its windows elsewhere.
            if (const auto found = state_->workspaces.find(id); found != state_->workspaces.end()) {
                wlr_ext_workspace_handle_v1_destroy(found->second);
                state_->workspaces.erase(found);
            }
            continue;
        }
        auto *handle = state_->handle_for(id);
        auto *group = state_->group_on(output);
        if (!handle || !group) {
            continue;
        }
        wlr_ext_workspace_group_handle_v1_output_enter(group, output);
        wlr_ext_workspace_handle_v1_set_group(handle, group);
        wlr_ext_workspace_handle_v1_set_active(handle, windows.workspace_visible(id));
        wlr_ext_workspace_handle_v1_set_urgent(handle, urgent.contains(id));
    }
    // Only now, so no workspace is ever left in a removed group.
    state_->remove_empty_groups();
} catch (...) {
}

} // namespace seaside
