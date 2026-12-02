#include "workspace_launch.hpp"
#include "workspace_runtime.hpp"

#include <cerrno>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <wayland-server-core.h>

namespace seaside {
namespace {
constexpr int window_timeout_ms = 8000;

struct ClientState {
    struct Registration {
        wl_listener listener;
        ClientState *state;
    } registration;
    wl_client *client = nullptr;
    WorkspaceId workspace;
    WorkspaceRuntime runtime;
    wl_event_source *timeout = nullptr;
    WorkspaceLaunchCompletion complete;

    ~ClientState() noexcept {
        if (timeout) {
            wl_event_source_remove(timeout);
        }
    }

    void finish(WorkspaceLaunchResult result) noexcept {
        if (const auto timer = std::exchange(timeout, nullptr)) {
            wl_event_source_remove(timer);
        }
        if (auto callback = std::exchange(complete, {})) {
            try {
                callback(result);
            } catch (...) {
            }
        }
    }
};

void destroy_client(wl_listener *listener, void *) noexcept {
    auto *registration = reinterpret_cast<ClientState::Registration *>(listener);
    std::unique_ptr<ClientState> state(registration->state);
    wl_list_remove(&listener->link);
    state->finish(std::unexpected(WorkspaceLaunchError::unsupported));
}

int launch_timeout(void *data) noexcept {
    auto &state = *static_cast<ClientState *>(data);
    wl_client_destroy(state.client);
    return 0;
}

ClientState *client_state(const wl_client *client) noexcept {
    if (client) {
        if (auto *listener = wl_client_get_destroy_late_listener(const_cast<wl_client *>(client),
                                                                 destroy_client)) {
            return reinterpret_cast<ClientState::Registration *>(listener)->state;
        }
    }
    return nullptr;
}
} // namespace

std::expected<WorkspaceConnection, int>
connect_workspace_client(wl_display *display, WorkspaceId workspace, std::string runtime) {
    auto state = std::make_unique<ClientState>();
    state->workspace = workspace;
    if (!runtime.empty()) {
        auto created = WorkspaceRuntime::create(display, std::move(runtime));
        if (!created) {
            return std::unexpected(created.error());
        }
        state->runtime = std::move(*created);
    }
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0) {
        return std::unexpected(errno);
    }
    auto *client = wl_client_create(display, sockets[0]);
    if (!client) {
        const auto error = errno;
        close(sockets[0]);
        close(sockets[1]);
        return std::unexpected(error);
    }
    state->client = client;
    state->registration = {{.link = {}, .notify = destroy_client}, state.get()};
    wl_client_add_destroy_late_listener(client, &state->registration.listener);
    const WorkspaceConnection connection{client, sockets[1], state->runtime.path()};
    state.release();
    return connection;
}

std::optional<WorkspaceId> workspace_client(const wl_client *client) noexcept {
    if (const auto *state = client_state(client)) {
        return state->workspace;
    }
    return {};
}

bool await_workspace_window(wl_client *client, WorkspaceLaunchCompletion complete) {
    auto *state = client_state(client);
    if (!state || state->timeout) {
        return false;
    }
    auto *loop = wl_display_get_event_loop(wl_client_get_display(client));
    state->timeout = wl_event_loop_add_timer(loop, launch_timeout, state);
    if (!state->timeout || wl_event_source_timer_update(state->timeout, window_timeout_ms) < 0) {
        return false;
    }
    state->complete = std::move(complete);
    return true;
}

void finish_workspace_launch(wl_client *client, WorkspaceLaunchResult result) noexcept {
    if (auto *state = client_state(client)) {
        state->finish(result);
    }
}

} // namespace seaside
