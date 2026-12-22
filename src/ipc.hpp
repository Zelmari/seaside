#ifndef SEASIDE_IPC_HPP
#define SEASIDE_IPC_HPP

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
    void event(std::string_view name, IpcJson data) noexcept;
    // Automation keeps state for the lifetime of one control connection.
    void on_automation(PeerHandler handler, PeerClosed closed);

  private:
    struct Impl;
    explicit IpcServer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace seaside
#endif
