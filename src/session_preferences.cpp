#include "session_preferences.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string_view>
#include <systemd/sd-bus.h>
#include <utility>

namespace seaside {
namespace {
using namespace std::chrono_literals;
using Message = std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)>;

constexpr char appearance_namespace[] = "org.freedesktop.appearance";
constexpr char interface_namespace[] = "org.gnome.desktop.interface";
constexpr char settings_path[] = "/org/freedesktop/portal/desktop";
constexpr char settings_interface[] = "org.freedesktop.impl.portal.Settings";
constexpr char settings_service[] = "org.freedesktop.impl.portal.desktop.seaside";
constexpr char gtk_settings_service[] = "org.freedesktop.impl.portal.desktop.gtk";
constexpr char power_service[] = "org.freedesktop.UPower.PowerProfiles";
constexpr char power_path[] = "/org/freedesktop/UPower/PowerProfiles";

Message method(sd_bus *bus, const char *destination, const char *path, const char *interface,
               const char *name) noexcept {
    sd_bus_message *raw = nullptr;
    if (bus) {
        sd_bus_message_new_method_call(bus, &raw, destination, path, interface, name);
    }
    return Message(raw, sd_bus_message_unref);
}

bool namespace_matches(std::string_view pattern, std::string_view name) noexcept {
    if (pattern.empty() || pattern == name) {
        return true;
    }
    if (pattern.ends_with(".*")) {
        pattern.remove_suffix(1);
        return name.starts_with(pattern);
    }
    return false;
}

// A setting that Seaside answers itself, over the GTK backend's value.
struct OwnSetting {
    std::string_view name_space;
    const char *key;
    // The D-Bus type: "s" uses the text, and "u" and "i" use the number.
    const char *type;
    std::string_view text;
    std::int32_t number;
    bool operator==(const OwnSetting &) const = default;
};

// Borrows its text from the appearance.
std::array<OwnSetting, 3> own_settings(const SessionAppearance &appearance) noexcept {
    return {{{appearance_namespace, "color-scheme", "u", "",
              appearance.color_scheme == ColorScheme::dark ? 1 : 2},
             {interface_namespace, "cursor-theme", "s", appearance.cursor_theme, 0},
             {interface_namespace, "cursor-size", "i", "", appearance.cursor_size}}};
}

const OwnSetting *find_setting(std::span<const OwnSetting> settings, std::string_view name_space,
                               std::string_view key) noexcept {
    const auto found = std::ranges::find_if(settings, [&](const auto &setting) {
        return setting.name_space == name_space && setting.key == key;
    });
    return found == settings.end() ? nullptr : &*found;
}

int append_value(sd_bus_message *message, const OwnSetting &setting) noexcept {
    if (*setting.type == 's') {
        return sd_bus_message_append(message, "v", setting.type, setting.text.data());
    }
    return sd_bus_message_append(message, "v", setting.type, setting.number);
}

int setting_not_found(sd_bus_message *request) noexcept {
    return sd_bus_reply_method_errorf(request, "org.freedesktop.portal.Error.NotFound",
                                      "Requested setting not found");
}

template <typename Reply>
int forward_setting(SessionBus &bus, sd_bus_message *request, Reply respond) {
    auto call = method(bus.native_handle(), gtk_settings_service, settings_path, settings_interface,
                       sd_bus_message_get_member(request));
    if (!call || sd_bus_message_rewind(request, true) < 0 ||
        sd_bus_message_copy(call.get(), request, true) < 0) {
        return respond(request, BusReply{});
    }
    auto incoming =
        std::shared_ptr<sd_bus_message>(sd_bus_message_ref(request), sd_bus_message_unref);
    if (!bus.call(call.get(), 3s,
                  [incoming, respond](const BusReply &reply) { respond(incoming.get(), reply); })) {
        return respond(request, BusReply{});
    }
    return 1;
}

int copy_setting(sd_bus_message *request, sd_bus_message *source) noexcept {
    sd_bus_message *raw = nullptr;
    if (int code = sd_bus_message_new_method_return(request, &raw); code < 0) {
        return code;
    }
    Message reply(raw, sd_bus_message_unref);
    if (int code = sd_bus_message_copy(reply.get(), source, true); code < 0) {
        return code;
    }
    return sd_bus_send(nullptr, reply.get(), nullptr);
}

bool append_settings_namespace(sd_bus_message *reply, sd_bus_message *source, const char *name,
                               std::span<const OwnSetting> settings) noexcept {
    if (sd_bus_message_open_container(reply, 'e', "sa{sv}") < 0 ||
        sd_bus_message_append(reply, "s", name) < 0) {
        return false;
    }
    if (std::ranges::find(settings, name, &OwnSetting::name_space) == settings.end()) {
        return source && sd_bus_message_copy(reply, source, false) > 0 &&
               sd_bus_message_close_container(reply) >= 0;
    }

    if (sd_bus_message_open_container(reply, 'a', "{sv}") < 0) {
        return false;
    }
    for (const auto &setting : settings) {
        if (setting.name_space == name &&
            (sd_bus_message_open_container(reply, 'e', "sv") < 0 ||
             sd_bus_message_append(reply, "s", setting.key) < 0 ||
             append_value(reply, setting) < 0 || sd_bus_message_close_container(reply) < 0)) {
            return false;
        }
    }
    if (source) {
        if (sd_bus_message_enter_container(source, 'a', "{sv}") <= 0) {
            return false;
        }
        int entry;
        while ((entry = sd_bus_message_enter_container(source, 'e', "sv")) > 0) {
            const char *key = nullptr;
            if (sd_bus_message_read(source, "s", &key) <= 0) {
                return false;
            }
            if (find_setting(settings, name, key)) {
                if (sd_bus_message_skip(source, "v") < 0) {
                    return false;
                }
            } else if (sd_bus_message_open_container(reply, 'e', "sv") < 0 ||
                       sd_bus_message_append(reply, "s", key) < 0 ||
                       sd_bus_message_copy(reply, source, false) <= 0 ||
                       sd_bus_message_close_container(reply) < 0) {
                return false;
            }
            if (sd_bus_message_exit_container(source) < 0) {
                return false;
            }
        }
        if (entry < 0 || sd_bus_message_exit_container(source) < 0) {
            return false;
        }
    }
    return sd_bus_message_close_container(reply) >= 0 && sd_bus_message_close_container(reply) >= 0;
}

int merge_settings(sd_bus_message *request, sd_bus_message *source,
                   std::span<const OwnSetting> settings) noexcept {
    sd_bus_message *raw = nullptr;
    if (int code = sd_bus_message_new_method_return(request, &raw); code < 0) {
        return code;
    }
    Message reply(raw, sd_bus_message_unref);
    if (int code = sd_bus_message_open_container(raw, 'a', "{sa{sv}}"); code < 0) {
        return code;
    }
    // Without the GTK backend, publish only the freedesktop namespace. Toolkits
    // take a GNOME namespace with two keys for a complete set of settings.
    bool appearance_missing = std::ranges::find(settings, appearance_namespace,
                                                &OwnSetting::name_space) != settings.end();
    if (source && sd_bus_message_enter_container(source, 'a', "{sa{sv}}") > 0) {
        int entry;
        while ((entry = sd_bus_message_enter_container(source, 'e', "sa{sv}")) > 0) {
            const char *name = nullptr;
            if (sd_bus_message_read(source, "s", &name) <= 0) {
                return -EBADMSG;
            }
            if (!append_settings_namespace(raw, source, name, settings) ||
                sd_bus_message_exit_container(source) < 0) {
                return -EBADMSG;
            }
            if (name == std::string_view(appearance_namespace)) {
                appearance_missing = false;
            }
        }
        if (entry < 0 || sd_bus_message_exit_container(source) < 0) {
            return -EBADMSG;
        }
    }
    if (appearance_missing &&
        !append_settings_namespace(raw, nullptr, appearance_namespace, settings)) {
        return -ENOMEM;
    }
    if (int code = sd_bus_message_close_container(raw); code < 0) {
        return code;
    }
    return sd_bus_send(nullptr, raw, nullptr);
}

// Return the policy name used in Seaside configuration and IPC.
std::string_view common_profile_name(std::string_view name) noexcept {
    return name == "power-saver" ? "saver" : name;
}

const char *daemon_profile_name(PowerProfile profile) noexcept {
    return profile == PowerProfile::saver ? "power-saver" : power_profile_name(profile);
}

bool parse_profiles(sd_bus_message *message, std::vector<std::string> &profiles) {
    if (sd_bus_message_enter_container(message, 'v', "aa{sv}") <= 0 ||
        sd_bus_message_enter_container(message, 'a', "a{sv}") <= 0) {
        return false;
    }
    int row;
    while ((row = sd_bus_message_enter_container(message, 'a', "{sv}")) > 0) {
        int field;
        while ((field = sd_bus_message_enter_container(message, 'e', "sv")) > 0) {
            const char *key = nullptr;
            const char *value = nullptr;
            if (sd_bus_message_read(message, "s", &key) <= 0) {
                return false;
            }
            if (std::string_view(key) == "Profile") {
                if (sd_bus_message_read(message, "v", "s", &value) <= 0) {
                    return false;
                }
                profiles.emplace_back(common_profile_name(value));
            } else if (sd_bus_message_skip(message, "v") < 0) {
                return false;
            }
            if (sd_bus_message_exit_container(message) < 0) {
                return false;
            }
        }
        if (field < 0 || sd_bus_message_exit_container(message) < 0) {
            return false;
        }
    }
    return row == 0 && sd_bus_message_exit_container(message) >= 0 &&
           sd_bus_message_exit_container(message) >= 0;
}

bool parse_power_state(sd_bus_message *message, PowerProfiles::Status &status) {
    if (!message || sd_bus_message_enter_container(message, 'a', "{sv}") <= 0) {
        return false;
    }
    int entry;
    while ((entry = sd_bus_message_enter_container(message, 'e', "sv")) > 0) {
        const char *key = nullptr;
        if (sd_bus_message_read(message, "s", &key) <= 0) {
            return false;
        }
        const std::string_view field(key);
        if (field == "ActiveProfile") {
            const char *value = nullptr;
            if (sd_bus_message_read(message, "v", "s", &value) <= 0) {
                return false;
            }
            status.effective = std::string(common_profile_name(value));
        } else if (field == "Profiles") {
            if (!parse_profiles(message, status.available)) {
                return false;
            }
        } else if (sd_bus_message_skip(message, "v") < 0) {
            return false;
        }
        if (sd_bus_message_exit_container(message) < 0) {
            return false;
        }
    }
    return entry == 0 && sd_bus_message_exit_container(message) >= 0 && status.effective &&
           !status.available.empty();
}
} // namespace

std::unique_ptr<SettingsPortal> SettingsPortal::start(SessionBus &bus,
                                                      SessionAppearance appearance) noexcept try {
    static const sd_bus_vtable vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("Read", "ss", "v", read, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("ReadAll", "as", "a{sa{sv}}", read_all, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_PROPERTY(
            "version", "u",
            [](sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *,
               sd_bus_error *) { return sd_bus_message_append(reply, "u", 1U); },
            0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_SIGNAL("SettingChanged", "ssv", 0),
        SD_BUS_VTABLE_END};
    auto portal = std::unique_ptr<SettingsPortal>(new SettingsPortal(bus, std::move(appearance)));
    if (sd_bus_add_object_vtable(bus.native_handle(), &portal->object_, settings_path,
                                 settings_interface, vtable, portal.get()) < 0 ||
        sd_bus_match_signal_async(
            bus.native_handle(), &portal->gtk_changes_, gtk_settings_service, settings_path,
            settings_interface, "SettingChanged", relay_changed,
            [](sd_bus_message *reply, void *, sd_bus_error *) {
                if (sd_bus_message_is_method_error(reply, nullptr) > 0) {
                    std::fputs("seaside: could not subscribe to GTK settings changes\n", stderr);
                }
                return 0;
            },
            portal.get()) < 0) {
        return {};
    }
    auto request = method(bus.native_handle(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "RequestName");
    constexpr unsigned do_not_queue = 4;
    if (!request ||
        sd_bus_message_append(request.get(), "su", settings_service, do_not_queue) < 0) {
        return {};
    }
    auto *self = portal.get();
    auto pending = bus.call(request.get(), 3s, [self](const BusReply &reply) {
        self->name_call_.reset();
        unsigned result = 0;
        self->owns_name_ = reply.error == BusError::none &&
                           sd_bus_message_read(reply.message, "u", &result) > 0 &&
                           (result == 1 || result == 4);
        if (!self->owns_name_) {
            std::fputs("seaside: could not publish the session appearance preference\n", stderr);
        }
    });
    if (!pending) {
        return {};
    }
    portal->name_call_ = *pending;
    return portal;
} catch (...) {
    return {};
}

SettingsPortal::~SettingsPortal() {
    if (name_call_) {
        (void)bus_.cancel(*name_call_);
    }
    sd_bus_slot_unref(gtk_changes_);
    sd_bus_slot_unref(object_);
    if (auto *native = bus_.native_handle(); native && (owns_name_ || name_call_)) {
        sd_bus_release_name_async(native, nullptr, settings_service, nullptr, nullptr);
        bus_.refresh_events();
    }
}

void SettingsPortal::set(SessionAppearance appearance) noexcept {
    const auto previous = std::exchange(*appearance_, std::move(appearance));
    auto *native = bus_.native_handle();
    if (previous == *appearance_ || !owns_name_ || !native) {
        return;
    }
    const auto before = own_settings(previous), now = own_settings(*appearance_);
    for (std::size_t i = 0; i < now.size(); ++i) {
        sd_bus_message *raw = nullptr;
        if (before[i] == now[i] ||
            sd_bus_message_new_signal(native, &raw, settings_path, settings_interface,
                                      "SettingChanged") < 0) {
            continue;
        }
        const Message changed(raw, sd_bus_message_unref);
        if (sd_bus_message_append(raw, "ss", now[i].name_space.data(), now[i].key) >= 0 &&
            append_value(raw, now[i]) >= 0) {
            sd_bus_send(nullptr, raw, nullptr);
        }
    }
    bus_.refresh_events();
}

int SettingsPortal::read(sd_bus_message *message, void *data, sd_bus_error *) noexcept try {
    auto &self = *static_cast<SettingsPortal *>(data);
    const char *name = nullptr;
    const char *key = nullptr;
    if (const auto result = sd_bus_message_read(message, "ss", &name, &key); result < 0) {
        return result;
    }
    if (const auto settings = own_settings(*self.appearance_);
        const auto *setting = find_setting(settings, name, key)) {
        sd_bus_message *raw = nullptr;
        if (const int code = sd_bus_message_new_method_return(message, &raw); code < 0) {
            return code;
        }
        const Message reply(raw, sd_bus_message_unref);
        const int code = append_value(raw, *setting);
        return code < 0 ? code : sd_bus_send(nullptr, raw, nullptr);
    }
    return forward_setting(self.bus_, message, [](sd_bus_message *request, const BusReply &reply) {
        if (reply.error == BusError::none && reply.message &&
            sd_bus_message_has_signature(reply.message, "v") > 0) {
            if (copy_setting(request, reply.message) >= 0) {
                return 1;
            }
        }
        return setting_not_found(request);
    });
} catch (...) {
    return -ENOMEM;
}

int SettingsPortal::read_all(sd_bus_message *message, void *data, sd_bus_error *) noexcept try {
    auto &self = *static_cast<SettingsPortal *>(data);
    auto code = sd_bus_message_enter_container(message, 'a', "s");
    if (code <= 0) {
        return code < 0 ? code : -EINVAL;
    }
    bool appearance = false, interface = false;
    bool have_namespace = false;
    const char *pattern = nullptr;
    while ((code = sd_bus_message_read(message, "s", &pattern)) > 0) {
        have_namespace = true;
        appearance |= namespace_matches(pattern, appearance_namespace);
        interface |= namespace_matches(pattern, interface_namespace);
    }
    if (code < 0 || (code = sd_bus_message_exit_container(message)) < 0) {
        return code;
    }
    return forward_setting(
        self.bus_, message,
        [weak = std::weak_ptr(self.appearance_), appearance = !have_namespace || appearance,
         interface = !have_namespace || interface](sd_bus_message *request, const BusReply &reply) {
            const auto current = weak.lock();
            if (!current) {
                return setting_not_found(request);
            }
            const auto all = own_settings(*current);
            const std::span settings =
                std::span(all)
                    .subspan(appearance ? 0 : 1)
                    .first(interface ? (appearance ? 3 : 2) : (appearance ? 1 : 0));
            auto *source = reply.error == BusError::none ? reply.message : nullptr;
            if (source && sd_bus_message_has_signature(source, "a{sa{sv}}") > 0 &&
                merge_settings(request, source, settings) >= 0) {
                return 1;
            }
            return merge_settings(request, nullptr, settings);
        });
} catch (...) {
    return -ENOMEM;
}

int SettingsPortal::relay_changed(sd_bus_message *message, void *data, sd_bus_error *) noexcept {
    const auto &self = *static_cast<SettingsPortal *>(data);
    // The broker validates the well-known sender for broadcasts. Directed
    // signals reach the connection regardless of its broker match rules.
    if (!self.owns_name_ || sd_bus_message_get_destination(message) ||
        sd_bus_message_has_signature(message, "ssv") <= 0) {
        return 0;
    }
    const char *name = nullptr;
    const char *key = nullptr;
    if (sd_bus_message_read(message, "ss", &name, &key) <= 0 ||
        find_setting(own_settings(*self.appearance_), name, key)) {
        return 0;
    }
    sd_bus_message *raw = nullptr;
    if (sd_bus_message_new_signal(self.bus_.native_handle(), &raw, settings_path,
                                  settings_interface, "SettingChanged") >= 0) {
        Message relayed(raw, sd_bus_message_unref);
        if (sd_bus_message_rewind(message, true) >= 0 &&
            sd_bus_message_copy(raw, message, true) > 0) {
            sd_bus_send(nullptr, raw, nullptr);
        }
    }
    return 0;
}

const char *power_profile_name(PowerProfile profile) noexcept {
    switch (profile) {
    case PowerProfile::saver:
        return "saver";
    case PowerProfile::balanced:
        return "balanced";
    case PowerProfile::performance:
        return "performance";
    }
    return "balanced";
}

PowerProfiles::PowerProfiles(wl_event_loop *loop, ObservedChange observed_change,
                             std::chrono::milliseconds retry_delay)
    : loop_(loop), observed_change_(std::move(observed_change)),
      retry_(loop, [this] { refresh(); }, {.after_fault = retry_delay, .first = retry_delay}) {}

void PowerProfiles::configure(std::optional<PowerProfile> profile) noexcept {
    if (profile == requested_) {
        return;
    }
    if (pending_) {
        (void)bus_->cancel(*pending_);
        pending_.reset();
    }
    requested_ = profile;
    profile_pending_ = profile.has_value();
    status_.state = profile_pending_ ? "checking" : "system";
    refresh();
}

void PowerProfiles::set_active(bool active) noexcept {
    if (active == active_) {
        return;
    }
    active_ = active;
    if (active && (!std::exchange(started_, true) || profile_pending_)) {
        refresh();
    }
}

void PowerProfiles::stop() noexcept {
    active_ = started_ = false;
    retry_.stop();
    pending_.reset();
    bus_.reset();
}

int PowerProfiles::on_service_signal(sd_bus_message *message, void *self, sd_bus_error *) noexcept {
    auto &profiles = *static_cast<PowerProfiles *>(self);
    const char *name = nullptr, *old_owner = nullptr, *new_owner = nullptr;
    if (sd_bus_message_is_signal(message, "org.freedesktop.DBus", "NameOwnerChanged") > 0 &&
        sd_bus_message_read(message, "sss", &name, &old_owner, &new_owner) > 0 && !*new_owner) {
        // Asking for a profile starts the service again. Wait a little, in
        // case it keeps failing.
        profiles.mark_unavailable(false);
        if (profiles.requested_) {
            profiles.retry_.fault();
        }
    } else {
        profiles.refresh();
    }
    return 0;
}

bool PowerProfiles::connect() {
    const auto *address = std::getenv("DBUS_SYSTEM_BUS_ADDRESS");
    auto bus =
        SessionBus::connect(loop_, address ? address : "unix:path=/run/dbus/system_bus_socket");
    if (!bus) {
        return false;
    }
    // The bus owns these matches. They are installed before the first
    // question, so no later change is missed.
    const auto name = std::string(power_service);
    for (const auto &rule :
         {"type='signal',path='" + std::string(power_path) +
              "',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',arg0='" +
              name + "'",
          "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
          "member='NameOwnerChanged',arg0='" +
              name + "'"}) {
        if (sd_bus_add_match_async((*bus)->native_handle(), nullptr, rule.c_str(),
                                   on_service_signal, nullptr, this) < 0) {
            return false;
        }
    }
    bus_ = std::move(*bus);
    bus_->on_lost([this] {
        pending_.reset();
        bus_.reset();
        mark_unavailable();
    });
    return true;
}

// Changes that arrive during a question are part of its answer.
void PowerProfiles::refresh() noexcept try {
    if (!started_ || pending_) {
        return;
    }
    if (bus_ || connect()) {
        query();
    } else {
        mark_unavailable();
    }
} catch (...) {
    mark_unavailable();
}

void PowerProfiles::query() {
    auto request = method(bus_->native_handle(), power_service, power_path,
                          "org.freedesktop.DBus.Properties", "GetAll");
    if (!request || sd_bus_message_set_auto_start(request.get(), requested_.has_value()) < 0 ||
        sd_bus_message_append(request.get(), "s", power_service) < 0) {
        mark_unavailable();
        return;
    }
    const auto call = bus_->call(request.get(), 2s, [this](const BusReply &reply) {
        pending_.reset();
        read_state(reply);
    });
    if (call) {
        pending_ = *call;
    } else {
        mark_unavailable();
    }
}

void PowerProfiles::read_state(const BusReply &reply) noexcept try {
    Status observed;
    if (reply.error != BusError::none || !parse_power_state(reply.message, observed)) {
        const auto *error = reply.message ? sd_bus_message_get_error(reply.message) : nullptr;
        // The bus says when a missing service appears.
        const bool missing =
            error && (sd_bus_error_has_name(error, SD_BUS_ERROR_SERVICE_UNKNOWN) > 0 ||
                      sd_bus_error_has_name(error, SD_BUS_ERROR_NAME_HAS_NO_OWNER) > 0);
        mark_unavailable(!missing);
        return;
    }
    retry_.succeeded();
    observed.state = status_.state;
    const char *desired = requested_ ? power_profile_name(*requested_) : nullptr;
    if (!desired) {
        observed.state = "system";
    } else if (std::ranges::find(observed.available, desired) == observed.available.end()) {
        observed.state = "unsupported";
        profile_pending_ = true;
    } else if (observed.effective == desired) {
        observed.state = "applied";
        profile_pending_ = false;
    } else if (profile_pending_ && active_) {
        set_observed_status(std::move(observed));
        select();
        return;
    } else if (observed.state == "applied") {
        observed.state = "changed-externally";
    }
    set_observed_status(std::move(observed));
} catch (...) {
    mark_unavailable();
}

void PowerProfiles::select() noexcept try {
    auto request = method(bus_->native_handle(), power_service, power_path,
                          "org.freedesktop.DBus.Properties", "Set");
    if (!request || sd_bus_message_append(request.get(), "ssv", power_service, "ActiveProfile", "s",
                                          daemon_profile_name(*requested_)) < 0) {
        mark_unavailable();
        return;
    }
    const auto call = bus_->call(request.get(), 2s, [this](const BusReply &reply) {
        pending_.reset();
        if (reply.error == BusError::none) {
            profile_pending_ = false;
        } else if (reply.native_error == -EPERM || reply.native_error == -EACCES) {
            profile_pending_ = false;
            if (status_.state != "denied") {
                status_.state = "denied";
                notify_observed_change();
            }
        } else {
            mark_unavailable();
            return;
        }
        refresh();
    });
    if (call) {
        pending_ = *call;
    } else {
        mark_unavailable();
    }
} catch (...) {
    mark_unavailable();
}

void PowerProfiles::mark_unavailable(bool retry) noexcept {
    profile_pending_ = requested_.has_value();
    if (retry) {
        retry_.failed();
    } else {
        retry_.stop();
    }
    set_observed_status({.effective = {}, .available = {}, .state = "unavailable"});
}

void PowerProfiles::set_observed_status(Status status) noexcept {
    if (status_ != status) {
        status_ = std::move(status);
        notify_observed_change();
    }
}

void PowerProfiles::notify_observed_change() noexcept try { observed_change_(); } catch (...) {
}
} // namespace seaside
