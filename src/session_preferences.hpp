#ifndef SEASIDE_SESSION_PREFERENCES_HPP
#define SEASIDE_SESSION_PREFERENCES_HPP

#include "config.hpp"
#include "service_retry.hpp"
#include "session_bus.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sd_bus_slot;
struct sd_bus_error;

namespace seaside {

// The preferences that apps read from the Settings portal.
struct SessionAppearance {
    ColorScheme color_scheme = ColorScheme::dark;
    std::string cursor_theme;
    int cursor_size = 0;
    bool operator==(const SessionAppearance &) const = default;
};

class SettingsPortal final {
  public:
    static std::unique_ptr<SettingsPortal> start(SessionBus &bus,
                                                 SessionAppearance appearance) noexcept;
    ~SettingsPortal();
    SettingsPortal(const SettingsPortal &) = delete;
    SettingsPortal &operator=(const SettingsPortal &) = delete;

    void set(SessionAppearance appearance) noexcept;

  private:
    SettingsPortal(SessionBus &bus, SessionAppearance appearance)
        : bus_(bus), appearance_(std::make_shared<SessionAppearance>(std::move(appearance))) {}
    static int read(sd_bus_message *message, void *data, struct sd_bus_error *) noexcept;
    static int read_all(sd_bus_message *message, void *data, struct sd_bus_error *) noexcept;
    static int relay_changed(sd_bus_message *message, void *data, struct sd_bus_error *) noexcept;

    SessionBus &bus_;
    std::shared_ptr<SessionAppearance> appearance_;
    sd_bus_slot *object_ = nullptr;
    sd_bus_slot *gtk_changes_ = nullptr;
    std::optional<SessionBus::CallId> name_call_;
    bool owns_name_ = false;
};

const char *power_profile_name(PowerProfile profile) noexcept;

// Follows the power profile service on the system bus, and selects a profile if
// the user asked for one. The service announces its changes.
class PowerProfiles final {
  public:
    struct Status {
        std::optional<std::string> effective;
        std::vector<std::string> available;
        std::string_view state = "checking";

        bool operator==(const Status &) const = default;
    };

    using ObservedChange = std::function<void()>;

    explicit PowerProfiles(wl_event_loop *loop, ObservedChange observed_change,
                           std::chrono::milliseconds retry_delay = std::chrono::seconds(3));
    ~PowerProfiles() = default;
    PowerProfiles(const PowerProfiles &) = delete;
    PowerProfiles &operator=(const PowerProfiles &) = delete;

    void configure(std::optional<PowerProfile> profile) noexcept;
    // The first activation connects. A profile is only selected while the
    // session is active, because the system may refuse it otherwise.
    void set_active(bool active) noexcept;
    void stop() noexcept;
    const Status &status() const noexcept { return status_; }

  private:
    static int on_service_signal(sd_bus_message *message, void *self,
                                 struct sd_bus_error *) noexcept;
    bool connect();
    void refresh() noexcept;
    void query();
    void read_state(const BusReply &reply) noexcept;
    void select() noexcept;
    void mark_unavailable(bool retry = true) noexcept;
    void set_observed_status(Status status) noexcept;
    void notify_observed_change() noexcept;

    wl_event_loop *loop_;
    ObservedChange observed_change_;
    ServiceRetry retry_;
    std::unique_ptr<SessionBus> bus_;
    std::optional<SessionBus::CallId> pending_;
    std::optional<PowerProfile> requested_;
    Status status_;
    bool profile_pending_ = false;
    bool active_ = false;
    bool started_ = false;
};

} // namespace seaside
#endif
