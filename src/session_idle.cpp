#include "session_idle.hpp"

#include "idle_policy.hpp"
#include "session_bus.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <systemd/sd-bus.h>
#include <utility>

namespace seaside {
namespace {

using namespace std::chrono_literals;
using Message = std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)>;

constexpr char screensaver_service[] = "org.freedesktop.ScreenSaver";
constexpr char screensaver_interface[] = "org.freedesktop.ScreenSaver";
// Apps use either path.
constexpr char screensaver_path[] = "/org/freedesktop/ScreenSaver";
constexpr char screensaver_legacy_path[] = "/ScreenSaver";
constexpr char player_path[] = "/org/mpris/MediaPlayer2";
constexpr char player_interface[] = "org.mpris.MediaPlayer2.Player";
constexpr std::string_view player_namespace = "org.mpris.MediaPlayer2.";
constexpr auto probe_timeout = 500ms;
constexpr std::size_t max_probes = 64;

Message method(SessionBus &bus, const char *destination, const char *path, const char *interface,
               const char *name) noexcept {
    sd_bus_message *raw = nullptr;
    if (auto *native = bus.native_handle();
        !native ||
        sd_bus_message_new_method_call(native, &raw, destination, path, interface, name) < 0)
        return Message(nullptr, sd_bus_message_unref);
    Message request(raw, sd_bus_message_unref);
    if (sd_bus_message_set_auto_start(raw, 0) < 0)
        request.reset();
    return request;
}

// Reads a PlaybackStatus variant. Returns nothing if it is not one.
std::optional<bool> read_status(sd_bus_message *message) noexcept {
    const char *status = nullptr;
    if (sd_bus_message_read(message, "v", "s", &status) <= 0)
        return {};
    return std::string_view(status) == "Playing";
}

} // namespace

struct IdleBus::Impl : std::enable_shared_from_this<Impl> {
    struct Probe {
        std::string name;
        // Only the process of this unique name is missing.
        bool pid_only = false;
    };

    Impl(SessionBus &connection, Events callbacks) noexcept
        : bus(connection), events(std::move(callbacks)) {}

    ~Impl() {
        if (name_call)
            (void)bus.cancel(*name_call);
        if (probe_call)
            (void)bus.cancel(*probe_call);
        for (auto *slot : {object, legacy_object, owners, properties})
            sd_bus_slot_unref(slot);
        if (auto *native = bus.native_handle(); native && (owns_name || name_call)) {
            sd_bus_release_name_async(native, nullptr, screensaver_service, nullptr, nullptr);
            bus.refresh_events();
        }
    }

    SessionBus &bus;
    Events events;
    sd_bus_slot *object = nullptr, *legacy_object = nullptr, *owners = nullptr,
                *properties = nullptr;
    InhibitCookies cookies;
    PlayingPlayers players;
    std::deque<Probe> probes;
    std::optional<SessionBus::CallId> name_call, probe_call;
    bool owns_name = false;

    void changed() const {
        if (events.changed)
            events.changed();
    }

    static Impl &from(void *data) noexcept { return *static_cast<Impl *>(data); }

    static int inhibit(sd_bus_message *message, void *data, sd_bus_error *error) noexcept {
        auto &self = from(data);
        const char *app = nullptr, *reason = nullptr;
        const char *sender = sd_bus_message_get_sender(message);
        if (const int code = sd_bus_message_read(message, "ss", &app, &reason); code < 0)
            return code;
        const auto cookie = sender ? self.cookies.add(sender) : 0;
        if (cookie == 0)
            return sd_bus_error_set(error, SD_BUS_ERROR_LIMITS_EXCEEDED,
                                    "Too many screen saver inhibitors");
        if (self.cookies.size() == 1)
            self.changed();
        return sd_bus_reply_method_return(message, "u", cookie);
    }

    static int uninhibit(sd_bus_message *message, void *data, sd_bus_error *) noexcept {
        auto &self = from(data);
        std::uint32_t cookie = 0;
        if (const int code = sd_bus_message_read(message, "u", &cookie); code < 0)
            return code;
        const char *sender = sd_bus_message_get_sender(message);
        if (sender && self.cookies.remove(cookie, sender) && self.cookies.empty())
            self.changed();
        return sd_bus_reply_method_return(message, "");
    }

    static int simulate_activity(sd_bus_message *message, void *data, sd_bus_error *) noexcept {
        auto &self = from(data);
        if (self.events.activity)
            self.events.activity();
        return sd_bus_reply_method_return(message, "");
    }

    static int get_active(sd_bus_message *message, void *, sd_bus_error *) noexcept {
        return sd_bus_reply_method_return(message, "b", 0);
    }

    static int owner_changed(sd_bus_message *message, void *data, sd_bus_error *) noexcept try {
        auto &self = from(data);
        const char *name = nullptr, *old_owner = nullptr, *new_owner = nullptr;
        if (sd_bus_message_read(message, "sss", &name, &old_owner, &new_owner) <= 0)
            return 0;
        const std::string_view well_known(name);
        if (well_known.starts_with(player_namespace)) {
            // A player went away or moved to another connection.
            if (*old_owner && self.players.drop(old_owner))
                self.changed();
            if (*new_owner)
                self.queue({std::string(well_known)});
        } else if (well_known.starts_with(':') && !*new_owner) {
            const bool was_inhibited = !self.cookies.empty();
            const bool lost = self.cookies.drop_owner(well_known);
            if (self.players.drop(well_known) || (lost && was_inhibited && self.cookies.empty()))
                self.changed();
        }
        return 0;
    } catch (...) {
        return 0;
    }

    static int properties_changed(sd_bus_message *message, void *data, sd_bus_error *) noexcept
        try {
        auto &self = from(data);
        const char *sender = sd_bus_message_get_sender(message);
        if (!sender || sender[0] != ':' || sd_bus_message_skip(message, "s") <= 0 ||
            sd_bus_message_enter_container(message, 'a', "{sv}") <= 0)
            return 0;
        while (sd_bus_message_enter_container(message, 'e', "sv") > 0) {
            const char *key = nullptr;
            if (sd_bus_message_read(message, "s", &key) <= 0)
                break;
            if (std::string_view(key) == "PlaybackStatus") {
                if (const auto playing = read_status(message))
                    self.update_player(sender, *playing);
                break;
            }
            if (sd_bus_message_skip(message, "v") <= 0 ||
                sd_bus_message_exit_container(message) < 0)
                break;
        }
        return 0;
    } catch (...) {
        return 0;
    }

    void update_player(std::string_view owner, bool playing) {
        if (players.set_playing(owner, playing))
            changed();
        if (players.knows(owner) && !players.has_pid(owner))
            queue({std::string(owner), true});
    }

    void queue(Probe probe) {
        if (probes.size() < max_probes)
            probes.push_back(std::move(probe));
        next_probe();
    }

    template <class Receive> bool call(Message &request, Receive receive) {
        if (!request)
            return false;
        auto id = bus.call(
            request.get(), probe_timeout,
            [weak = weak_from_this(), receive = std::move(receive)](const BusReply &reply) mutable {
                if (const auto self = weak.lock()) {
                    self->probe_call.reset();
                    receive(*self, reply);
                    self->next_probe();
                }
            });
        if (!id)
            return false;
        probe_call = *id;
        return true;
    }

    // One question at a time keeps this off the shared call limit.
    void next_probe() {
        while (!probe_call && !probes.empty()) {
            auto probe = std::move(probes.front());
            probes.pop_front();
            if (probe.pid_only) {
                if (!players.knows(probe.name) || players.has_pid(probe.name))
                    continue;
                auto request = method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                      "org.freedesktop.DBus", "GetConnectionUnixProcessID");
                if (request && sd_bus_message_append(request.get(), "s", probe.name.c_str()) >= 0 &&
                    call(request, [owner = probe.name](Impl &self, const BusReply &reply) {
                        std::uint32_t pid = 0;
                        if (reply.error == BusError::none &&
                            sd_bus_message_read(reply.message, "u", &pid) > 0 && pid > 0 &&
                            self.players.set_pid(owner, static_cast<pid_t>(pid)))
                            self.changed();
                    }))
                    return;
                continue;
            }
            auto request = method(bus, probe.name.c_str(), player_path,
                                  "org.freedesktop.DBus.Properties", "Get");
            if (request &&
                sd_bus_message_append(request.get(), "ss", player_interface, "PlaybackStatus") >=
                    0 &&
                call(request, [](Impl &self, const BusReply &reply) {
                    const char *sender =
                        reply.message ? sd_bus_message_get_sender(reply.message) : nullptr;
                    if (reply.error != BusError::none || !sender || sender[0] != ':')
                        return;
                    if (const auto playing = read_status(reply.message))
                        self.update_player(sender, *playing);
                }))
                return;
        }
    }

    void list_players() {
        auto request = method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                              "org.freedesktop.DBus", "ListNames");
        (void)call(request, [](Impl &self, const BusReply &reply) {
            if (reply.error != BusError::none ||
                sd_bus_message_enter_container(reply.message, 'a', "s") <= 0)
                return;
            const char *name = nullptr;
            while (sd_bus_message_read(reply.message, "s", &name) > 0)
                if (std::string_view(name).starts_with(player_namespace) &&
                    self.probes.size() < max_probes)
                    self.probes.push_back({name});
        });
    }

    bool start() {
        static const sd_bus_vtable vtable[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_METHOD("Inhibit", "ss", "u", inhibit, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("UnInhibit", "u", "", uninhibit, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("SimulateUserActivity", "", "", simulate_activity,
                          SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("GetActive", "", "b", get_active, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_VTABLE_END};
        auto *native = bus.native_handle();
        if (!native ||
            sd_bus_add_object_vtable(native, &object, screensaver_path, screensaver_interface,
                                     vtable, this) < 0 ||
            sd_bus_add_object_vtable(native, &legacy_object, screensaver_legacy_path,
                                     screensaver_interface, vtable, this) < 0 ||
            sd_bus_add_match_async(native, &owners,
                                   "type='signal',sender='org.freedesktop.DBus',"
                                   "interface='org.freedesktop.DBus',member='NameOwnerChanged'",
                                   owner_changed, nullptr, this) < 0 ||
            sd_bus_add_match_async(
                native, &properties,
                "type='signal',path='/org/mpris/MediaPlayer2',"
                "interface='org.freedesktop.DBus.Properties',"
                "member='PropertiesChanged',arg0='org.mpris.MediaPlayer2.Player'",
                properties_changed, nullptr, this) < 0)
            return false;
        auto request = method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                              "org.freedesktop.DBus", "RequestName");
        constexpr unsigned do_not_queue = 4;
        if (!request ||
            sd_bus_message_append(request.get(), "su", screensaver_service, do_not_queue) < 0)
            return false;
        auto pending =
            bus.call(request.get(), 3s, [weak = weak_from_this()](const BusReply &reply) {
                const auto self = weak.lock();
                if (!self)
                    return;
                self->name_call.reset();
                unsigned result = 0;
                self->owns_name = reply.error == BusError::none &&
                                  sd_bus_message_read(reply.message, "u", &result) > 0 &&
                                  (result == 1 || result == 4);
                if (!self->owns_name)
                    std::fputs("seaside: another program answers org.freedesktop.ScreenSaver; "
                               "its inhibitors do not reach Seaside\n",
                               stderr);
            });
        if (!pending)
            return false;
        name_call = *pending;
        list_players();
        return bus.refresh_events();
    }
};

IdleBus::IdleBus(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

IdleBus::~IdleBus() = default;

std::unique_ptr<IdleBus> IdleBus::start(SessionBus &bus, Events events) noexcept try {
    auto impl = std::make_shared<Impl>(bus, std::move(events));
    if (!impl->start())
        return {};
    return std::unique_ptr<IdleBus>(new IdleBus(std::move(impl)));
} catch (...) {
    return {};
}

bool IdleBus::inhibited() const noexcept {
    return !impl_->cookies.empty();
}

std::set<pid_t> IdleBus::playing() const {
    return impl_->players.playing();
}

} // namespace seaside
