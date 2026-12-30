#ifndef SEASIDE_IPC_HPP
#define SEASIDE_IPC_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

struct wl_event_loop;

namespace seaside {

using IpcJson = nlohmann::json;

struct IpcError {
    std::string code;
    std::string message;
};

using IpcResult = std::expected<IpcJson, IpcError>;

inline constexpr std::string_view ipc_busy = "busy";
// The error of everything that is refused while the session is locked.
IpcError ipc_locked_error();

inline constexpr auto ipc_event_names = std::to_array<std::string_view>({
    "window.mapped",
    "window.unmapped",
    "window.destroyed",
    "window.changed",
    "window.metadata_changed",
    "window.focused",
    "window.attention",
    "workspace.changed",
    "output.changed",
    "settings.changed",
    "settings.effective_changed",
    "config.error",
    "config.recovered",
    "integration.failed",
    "integration.recovered",
    "session.lock_changed",
    "colors.changed",
});
// Each listener keeps its choice of events in a 64-bit mask.
static_assert(ipc_event_names.size() <= 64);

// One of ipc_event_names. Any other name fails to compile.
class IpcEvent {
  public:
    consteval IpcEvent(const char *name)
        : index_(std::ranges::find(ipc_event_names, name) - ipc_event_names.begin()) {
        if (index_ == ipc_event_names.size()) {
            throw "Add the event to ipc_event_names";
        }
    }
    constexpr std::uint64_t bit() const noexcept { return std::uint64_t{1} << index_; }
    constexpr std::string_view name() const noexcept { return ipc_event_names[index_]; }

  private:
    std::size_t index_;
};

// Construction, state callbacks, event publication, and teardown all belong to
// the Wayland event-loop thread. Destroy after dispatch has stopped.
class IpcServer final {
  public:
    using Handler = std::function<IpcResult(std::string_view method, const IpcJson &params)>;
    using Completion = std::function<void(IpcResult)>;
    // Return an immediate result, or call the completion once on the
    // event-loop thread when the deferred result is available.
    using DeferredHandler = std::function<std::optional<IpcResult>(
        std::string_view method, const IpcJson &params, Completion)>;
    // An ipc_busy error holds the request and the ones behind it. It is tried
    // again shortly, and the peer only gets the error if that goes on.
    using PeerHandler =
        std::function<IpcResult(int peer, std::string_view method, const IpcJson &params)>;
    using PeerClosed = std::function<void(int peer)>;

    // The exit callback requests event-loop termination after the acknowledgement
    // has been written or its deadline expires.
    static std::expected<std::unique_ptr<IpcServer>, std::string>
    create(wl_event_loop *loop, std::string_view wayland_display, Handler handler,
           std::function<void()> on_exit, DeferredHandler deferred = {});
    ~IpcServer() noexcept;
    IpcServer(const IpcServer &) = delete;
    IpcServer &operator=(const IpcServer &) = delete;

    const std::string &path() const noexcept;
    void event(IpcEvent event, IpcJson data) noexcept;
    // While locked, only the methods and events in lock_policy.hpp work. This is
    // the one place that every request passes before anything handles it.
    void set_locked(bool locked) noexcept;
    // Automation keeps state for the lifetime of one control connection.
    void on_automation(PeerHandler handler, PeerClosed closed);

  private:
    struct Impl;
    explicit IpcServer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace seaside
#endif
