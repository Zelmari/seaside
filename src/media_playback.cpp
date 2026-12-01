#include "media_playback.hpp"
#include "session_bus.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <systemd/sd-bus.h>
#include <tuple>
#include <utility>
#include <vector>

namespace seaside {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Message = std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)>;

constexpr auto player_path = "/org/mpris/MediaPlayer2";
constexpr auto player_interface = "org.mpris.MediaPlayer2.Player";
constexpr auto properties_interface = "org.freedesktop.DBus.Properties";
constexpr std::string_view player_namespace = "org.mpris.MediaPlayer2.";

Message method(SessionBus &bus, const char *destination, const char *path, const char *interface,
               const char *name) {
    sd_bus_message *message = nullptr;
    const auto error = sd_bus_message_new_method_call(bus.native_handle(), &message, destination,
                                                      path, interface, name);
    Message request(message, sd_bus_message_unref);
    if (error < 0 || sd_bus_message_set_auto_start(request.get(), 0) < 0)
        request.reset();
    return request;
}

struct Player {
    std::string name;
    std::string owner;
    bool playing = false;
    bool status_known = false;
    bool can_control = false;
    bool can_play = false;
    bool can_pause = false;
    bool can_previous = false;
    bool can_next = false;

    bool supports(PlaybackAction action) const {
        if (!status_known || !can_control)
            return false;
        switch (action) {
        case PlaybackAction::play_pause:
            return can_pause && (playing || can_play);
        case PlaybackAction::previous:
            return can_previous;
        case PlaybackAction::next:
            return can_next;
        }
        return false;
    }
};

bool property(sd_bus_message *message, std::string_view key, Player &player) {
    if (key == "PlaybackStatus") {
        const char *status = nullptr;
        if (sd_bus_message_read(message, "v", "s", &status) <= 0)
            return false;
        const std::string_view value(status);
        player.playing = value == "Playing";
        player.status_known = player.playing || value == "Paused" || value == "Stopped";
        return true;
    }
    using Capability = std::pair<std::string_view, bool Player::*>;
    constexpr Capability capabilities[]{
        {"CanControl", &Player::can_control}, {"CanPlay", &Player::can_play},
        {"CanPause", &Player::can_pause},     {"CanGoPrevious", &Player::can_previous},
        {"CanGoNext", &Player::can_next},
    };
    const auto *capability = std::ranges::find(capabilities, key, &Capability::first);
    if (capability == std::end(capabilities))
        return sd_bus_message_skip(message, "v") > 0;
    int value = 0;
    if (sd_bus_message_read(message, "v", "b", &value) <= 0)
        return false;
    player.*(capability->second) = value != 0;
    return true;
}

std::optional<Player> read_player(const BusReply &reply, std::string name) {
    if (reply.error != BusError::none ||
        sd_bus_message_enter_container(reply.message, 'a', "{sv}") <= 0)
        return {};
    const char *sender = sd_bus_message_get_sender(reply.message);
    if (!sender || sender[0] != ':')
        return {};
    Player player{std::move(name), sender};
    int status = 0;
    while ((status = sd_bus_message_enter_container(reply.message, 'e', "sv")) > 0) {
        const char *key = nullptr;
        if (sd_bus_message_read(reply.message, "s", &key) <= 0 ||
            !property(reply.message, key, player) ||
            sd_bus_message_exit_container(reply.message) < 0)
            return {};
    }
    if (status < 0 || sd_bus_message_exit_container(reply.message) < 0)
        return {};
    return player;
}

const char *player_method(PlaybackAction action) {
    switch (action) {
    case PlaybackAction::play_pause:
        return "PlayPause";
    case PlaybackAction::previous:
        return "Previous";
    case PlaybackAction::next:
        return "Next";
    }
    return nullptr;
}

} // namespace

struct MediaPlayback::Impl : std::enable_shared_from_this<Impl> {
    struct Selection {
        PlaybackAction action;
        Clock::time_point deadline;
        std::deque<std::string> names;
        std::vector<Player> players;
        std::size_t outstanding = 0;
    };

    static constexpr auto probe_timeout = 100ms;
    static constexpr auto selection_timeout = 350ms;
    static constexpr std::size_t parallel_probes = 4;
    static constexpr std::size_t max_queue = 16;
    static constexpr std::size_t max_activity = 128;

    explicit Impl(SessionBus &connection) noexcept : bus(connection) {}
    ~Impl() { sd_bus_slot_unref(changes); }

    SessionBus &bus;
    sd_bus_slot *changes = nullptr;
    std::map<std::string, Clock::time_point, std::less<>> activity;
    std::deque<PlaybackAction> queued;
    std::optional<Selection> selecting;
    bool probing = false;

    void record_activity(std::string_view owner) {
        const auto at = Clock::now();
        if (auto found = activity.find(owner); found != activity.end()) {
            found->second = at;
            return;
        }
        if (activity.size() >= max_activity)
            activity.erase(
                std::ranges::min_element(activity, {}, &decltype(activity)::value_type::second));
        activity.emplace(owner, at);
    }

    static int properties_changed(sd_bus_message *message, void *data, sd_bus_error *) noexcept
        try {
        const auto *sender = sd_bus_message_get_sender(message);
        if (!sender || sender[0] != ':' || sd_bus_message_skip(message, "s") <= 0 ||
            sd_bus_message_enter_container(message, 'a', "{sv}") <= 0)
            return 0;
        while (sd_bus_message_enter_container(message, 'e', "sv") > 0) {
            const char *key = nullptr;
            if (sd_bus_message_read(message, "s", &key) <= 0)
                break;
            const std::string_view property_name(key);
            if (property_name == "PlaybackStatus" || property_name == "Metadata") {
                static_cast<Impl *>(data)->record_activity(sender);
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

    bool listen() {
        constexpr auto match = "type='signal',path='/org/mpris/MediaPlayer2',"
                               "interface='org.freedesktop.DBus.Properties',"
                               "member='PropertiesChanged',arg0='org.mpris.MediaPlayer2.Player'";
        return sd_bus_add_match_async(
                   bus.native_handle(), &changes, match, properties_changed,
                   [](sd_bus_message *, void *, sd_bus_error *) { return 0; }, this) >= 0 &&
               bus.refresh_events();
    }

    template <class Receive>
    bool call(const Message &request, std::chrono::microseconds timeout, Receive receive) {
        return request && bus.call(request.get(), timeout,
                                   [weak = weak_from_this(),
                                    receive = std::move(receive)](const BusReply &reply) mutable {
                                       if (const auto self = weak.lock())
                                           std::invoke(receive, *self, reply);
                                   });
    }

    void start_next() {
        while (!selecting && !queued.empty()) {
            const auto action = queued.front();
            queued.pop_front();
            selecting.emplace(Selection{action, Clock::now() + selection_timeout, {}, {}, 0});
            auto request = method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                  "org.freedesktop.DBus", "ListNames");
            if (call(request, probe_timeout, &Impl::read_names))
                return;
            selecting.reset();
        }
    }

    void finish() {
        selecting.reset();
        start_next();
    }

    void read_names(const BusReply &reply) {
        if (reply.error != BusError::none ||
            sd_bus_message_enter_container(reply.message, 'a', "s") <= 0) {
            finish();
            return;
        }
        const char *name = nullptr;
        while (sd_bus_message_read(reply.message, "s", &name) > 0) {
            if (std::string_view(name).starts_with(player_namespace))
                selecting->names.emplace_back(name);
        }
        std::ranges::sort(selecting->names);
        probe_players();
    }

    void probe_players() {
        if (probing)
            return;
        probing = true;
        auto &selection = *selecting;
        while (selection.outstanding < parallel_probes && !selection.names.empty()) {
            const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
                selection.deadline - Clock::now());
            if (remaining <= 0us)
                break;
            auto name = std::move(selection.names.front());
            selection.names.pop_front();
            auto request = method(bus, name.c_str(), player_path, properties_interface, "GetAll");
            if (!request || sd_bus_message_append(request.get(), "s", player_interface) < 0)
                continue;
            ++selection.outstanding;
            if (!call(request, std::min(remaining, std::chrono::microseconds(probe_timeout)),
                      [name = std::move(name)](Impl &self, const BusReply &reply) mutable {
                          auto &current = *self.selecting;
                          --current.outstanding;
                          if (auto player = read_player(reply, std::move(name));
                              player && player->supports(current.action))
                              current.players.push_back(std::move(*player));
                          self.probe_players();
                      }))
                --selection.outstanding;
        }
        probing = false;
        if (selection.outstanding == 0)
            dispatch();
    }

    void dispatch() {
        const auto &selection = *selecting;
        const auto rank = [&](const Player &player) {
            const auto found = activity.find(player.owner);
            return std::tuple(player.playing,
                              found == activity.end() ? Clock::time_point{} : found->second);
        };
        const auto best =
            std::ranges::max_element(selection.players, [&](const auto &a, const auto &b) {
                if (rank(a) != rank(b))
                    return rank(a) < rank(b);
                return a.name > b.name;
            });
        if (best != selection.players.end()) {
            // Use the responding unique name so a stopped or replaced player
            // cannot activate or redirect an action to a new owner.
            auto request = method(bus, best->owner.c_str(), player_path, player_interface,
                                  player_method(selection.action));
            if (call(request, probe_timeout,
                     [owner = best->owner](Impl &self, const BusReply &reply) {
                         if (reply.error == BusError::none)
                             self.record_activity(owner);
                         self.finish();
                     }))
                return;
        }
        finish();
    }
};

MediaPlayback::MediaPlayback(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

std::unique_ptr<MediaPlayback> MediaPlayback::start(SessionBus &bus) noexcept try {
    auto impl = std::make_shared<Impl>(bus);
    if (!impl->listen())
        return {};
    return std::unique_ptr<MediaPlayback>(new MediaPlayback(std::move(impl)));
} catch (...) {
    return {};
}

void MediaPlayback::invoke(PlaybackAction action) noexcept try {
    if (impl_->queued.size() < Impl::max_queue) {
        impl_->queued.push_back(action);
        impl_->start_next();
    }
} catch (...) {
}

} // namespace seaside
