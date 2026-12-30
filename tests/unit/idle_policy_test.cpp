#include "gamepad_activity.hpp"
#include "idle_policy.hpp"
#include "session_bus.hpp"
#include "session_idle.hpp"
#include "test_dbus_daemon.hpp"
#include "test_directory.hpp"

#include <chrono>
#include <cstdarg>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <linux/input.h>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <vector>
#include <wayland-server-core.h>

namespace {
using namespace std::chrono_literals;
using seaside::IdleRules;
using seaside::IdleWindow;
using seaside::WindowRect;

constexpr WindowRect monitor{1920, 0, 2560, 1440};

TEST(IdlePolicy, PatternsMatchAppIdsIgnoringCase) {
    EXPECT_TRUE(seaside::idle_pattern_matches("steam_app_*", "steam_app_1422450"));
    EXPECT_TRUE(seaside::idle_pattern_matches("steam_app_*", "Steam_App_1"));
    EXPECT_TRUE(seaside::idle_pattern_matches("gamescope", "gamescope"));
    EXPECT_TRUE(seaside::idle_pattern_matches("*.exe", "deadlock.exe"));
    EXPECT_TRUE(seaside::idle_pattern_matches("d?adlock*", "deadlock"));
    EXPECT_TRUE(seaside::idle_pattern_matches("*", ""));
    EXPECT_FALSE(seaside::idle_pattern_matches("steam_app_*", "steam"));
    EXPECT_FALSE(seaside::idle_pattern_matches("gamescope", "gamescope-wl"));
    EXPECT_FALSE(seaside::idle_pattern_matches("*.exe", "deadlock.exe.bak"));
}

TEST(IdlePolicy, FullscreenAlwaysKeepsAwake) {
    const IdleRules rules{.games = false, .media = false};
    EXPECT_TRUE(seaside::window_keeps_awake(rules, {.fullscreen = true}, monitor));
    EXPECT_FALSE(seaside::window_keeps_awake(rules, {.app_id = "foot"}, monitor));
}

TEST(IdlePolicy, BorderlessFloatingWindowCoveringTheMonitorIsAGame) {
    const IdleRules rules;
    const IdleWindow borderless{.geometry = monitor, .floating = true};
    EXPECT_TRUE(seaside::window_keeps_awake(rules, borderless, monitor));
    // A maximized or tiled window that fills a monitor without a bar is not.
    EXPECT_FALSE(seaside::window_keeps_awake(rules, {.geometry = monitor}, monitor));
    // Nor one that leaves part of the monitor free.
    EXPECT_FALSE(seaside::window_keeps_awake(
        rules, {.geometry = {1920, 0, 2560, 1400}, .floating = true}, monitor));
    EXPECT_FALSE(seaside::window_keeps_awake(
        rules, {.geometry = {0, 0, 2560, 1440}, .floating = true}, monitor));
    EXPECT_FALSE(seaside::window_keeps_awake({.games = false}, borderless, monitor));
}

TEST(IdlePolicy, GameAppIdsKeepAwakeWhenGamesDo) {
    const std::vector<std::string> games{"steam_app_*", "gamescope"};
    const IdleWindow game{.app_id = "steam_app_1422450", .geometry = {1920, 0, 1280, 720}};
    EXPECT_TRUE(seaside::window_keeps_awake({.game_app_ids = games}, game, monitor));
    EXPECT_FALSE(
        seaside::window_keeps_awake({.games = false, .game_app_ids = games}, game, monitor));
    EXPECT_FALSE(
        seaside::window_keeps_awake({.game_app_ids = games}, {.app_id = "firefox"}, monitor));
}

TEST(IdlePolicy, OnlyAVisibleWindowOfAPlayingPlayerKeepsAwake) {
    const std::set<pid_t> playing{42};
    const IdleRules rules{.playing = &playing};
    EXPECT_TRUE(seaside::window_keeps_awake(rules, {.app_id = "mpv", .pid = 42}, monitor));
    EXPECT_FALSE(seaside::window_keeps_awake(rules, {.app_id = "foot", .pid = 7}, monitor));
    EXPECT_FALSE(seaside::window_keeps_awake(rules, {.app_id = "mpv"}, monitor));
    EXPECT_FALSE(seaside::window_keeps_awake({.media = false, .playing = &playing},
                                             {.app_id = "mpv", .pid = 42}, monitor));
}

TEST(IdlePolicy, InhibitCookiesBelongToTheirConnection) {
    seaside::InhibitCookies cookies;
    const auto first = cookies.add(":1.5");
    const auto second = cookies.add(":1.6");
    ASSERT_NE(first, 0U);
    ASSERT_NE(second, 0U);
    EXPECT_NE(first, second);
    EXPECT_FALSE(cookies.remove(first, ":1.6"));
    EXPECT_TRUE(cookies.remove(first, ":1.5"));
    EXPECT_FALSE(cookies.remove(first, ":1.5"));
    EXPECT_FALSE(cookies.empty());
    EXPECT_TRUE(cookies.drop_owner(":1.6"));
    EXPECT_TRUE(cookies.empty());
    for (std::size_t i = 0; i < seaside::InhibitCookies::max_cookies; ++i)
        ASSERT_NE(cookies.add(":1.7"), 0U);
    EXPECT_EQ(cookies.add(":1.7"), 0U);
}

TEST(IdlePolicy, PlayersCountOnceTheirProcessIsKnown) {
    seaside::PlayingPlayers players;
    players.set_playing(":1.9", true);
    EXPECT_TRUE(players.playing().empty());
    EXPECT_TRUE(players.set_pid(":1.9", 99));
    EXPECT_EQ(players.playing(), std::set<pid_t>{99});
    EXPECT_TRUE(players.set_playing(":1.9", false));
    EXPECT_TRUE(players.playing().empty());
    players.set_playing(":1.9", true);
    EXPECT_TRUE(players.drop(":1.9"));
    EXPECT_TRUE(players.playing().empty());
    EXPECT_FALSE(players.set_pid(":1.10", 5));
}

TEST(IdlePolicy, GamepadFilterIgnoresSmallStickMovementAndReleases) {
    seaside::GamepadFilter filter;
    filter.set_axis(ABS_X, {-32768, 32767, 0});
    filter.set_axis(ABS_Z, {0, 1023, 0});
    EXPECT_TRUE(filter.counts(EV_KEY, BTN_SOUTH, 1));
    EXPECT_FALSE(filter.counts(EV_KEY, BTN_SOUTH, 0));
    EXPECT_FALSE(filter.counts(EV_SYN, SYN_REPORT, 0));
    EXPECT_TRUE(filter.counts(EV_ABS, ABS_HAT0X, -1));
    EXPECT_FALSE(filter.counts(EV_ABS, ABS_HAT0X, 0));
    // Drift and noise around rest.
    EXPECT_FALSE(filter.counts(EV_ABS, ABS_X, 900));
    EXPECT_FALSE(filter.counts(EV_ABS, ABS_X, -4000));
    EXPECT_TRUE(filter.counts(EV_ABS, ABS_X, 30000));
    // Measured from the last movement that counted.
    EXPECT_FALSE(filter.counts(EV_ABS, ABS_X, 26000));
    EXPECT_TRUE(filter.counts(EV_ABS, ABS_X, 0));
    EXPECT_FALSE(filter.counts(EV_ABS, ABS_Z, 3));
    EXPECT_TRUE(filter.counts(EV_ABS, ABS_Z, 800));
    EXPECT_FALSE(filter.counts(EV_ABS, ABS_RX, 30000));
}

TEST(IdlePolicy, GamepadWatchIgnoresDevicesItCannotUse) {
    seaside::test::Directory directory;
    std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> loop(wl_event_loop_create(),
                                                                          wl_event_loop_destroy);
    // A regular file is not an input device.
    ASSERT_TRUE(std::ofstream(directory.path() / "event0"));
    auto gamepads = seaside::GamepadActivity::start(loop.get(), [] {}, directory.path());
    ASSERT_NE(gamepads, nullptr);
    EXPECT_EQ(gamepads->devices(), 0U);
    ASSERT_TRUE(std::ofstream(directory.path() / "event1"));
    wl_event_loop_dispatch(loop.get(), 50);
    EXPECT_EQ(gamepads->devices(), 0U);
}

class IdleBusTest : public testing::Test {
  protected:
    using EventLoop = std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)>;
    using BusSlot = std::unique_ptr<sd_bus_slot, decltype(&sd_bus_slot_unref)>;
    using Message = std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)>;

    seaside::test::Directory directory;
    const std::string address = "unix:path=" + (directory.path() / "bus").string();
    seaside::test::PrivateDaemon daemon{address};
    EventLoop loop{wl_event_loop_create(), wl_event_loop_destroy};
    std::unique_ptr<seaside::SessionBus> compositor, client;
    std::unique_ptr<seaside::IdleBus> idle;
    unsigned changes = 0, activity = 0;
    const char *status = "Playing";

    void SetUp() override {
        ASSERT_TRUE(connect(compositor));
        ASSERT_TRUE(connect(client));
        idle = seaside::IdleBus::start(
            *compositor, {.changed = [this] { ++changes; }, .activity = [this] { ++activity; }});
        ASSERT_NE(idle, nullptr);
        // The name is taken once a call reaches the service.
        ASSERT_TRUE(pump_until([&] { return call("GetActive", nullptr).has_value(); }));
    }

    bool pump_until(const std::function<bool()> &ready) const {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!ready()) {
            if (std::chrono::steady_clock::now() >= deadline ||
                wl_event_loop_dispatch(loop.get(), 10) < 0)
                return false;
        }
        return true;
    }

    bool connect(std::unique_ptr<seaside::SessionBus> &target) {
        auto connection = seaside::SessionBus::connect(loop.get(), address);
        if (!connection)
            return false;
        target = std::move(*connection);
        return pump_until([&] { return target->ready(); });
    }

    // Calls the screen saver from the client. Returns the reply's number, if any.
    std::optional<std::uint32_t> call(const char *member, const char *signature, ...) {
        sd_bus_message *raw = nullptr;
        if (sd_bus_message_new_method_call(
                client->native_handle(), &raw, "org.freedesktop.ScreenSaver",
                "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", member) < 0)
            return {};
        Message request(raw, sd_bus_message_unref);
        if (signature) {
            va_list args;
            va_start(args, signature);
            const int code = sd_bus_message_appendv(raw, signature, args);
            va_end(args);
            if (code < 0)
                return {};
        }
        bool done = false;
        std::optional<std::uint32_t> result;
        if (!client->call(raw, 1s, [&](const seaside::BusReply &reply) {
                done = true;
                if (reply.error != seaside::BusError::none)
                    return;
                std::uint32_t value = 0;
                int active = 0;
                if (sd_bus_message_has_signature(reply.message, "u") > 0 &&
                    sd_bus_message_read(reply.message, "u", &value) > 0)
                    result = value;
                else if (sd_bus_message_read(reply.message, "b", &active) > 0)
                    result = active;
                else
                    result = 0;
            }))
            return {};
        if (!pump_until([&] { return done; }))
            return {};
        return result;
    }

    static int playback(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply,
                        void *data, sd_bus_error *) noexcept {
        return sd_bus_message_append(reply, "s", static_cast<IdleBusTest *>(data)->status);
    }
};

TEST_F(IdleBusTest, ScreenSaverInhibitLastsUntilUninhibitOrDisconnect) {
    const auto cookie = call("Inhibit", "ss", "firefox", "video-playing");
    ASSERT_TRUE(cookie.has_value());
    EXPECT_NE(*cookie, 0U);
    EXPECT_TRUE(idle->inhibited());
    EXPECT_EQ(changes, 1U);
    ASSERT_TRUE(call("UnInhibit", "u", *cookie).has_value());
    EXPECT_FALSE(idle->inhibited());
    EXPECT_EQ(changes, 2U);

    ASSERT_TRUE(call("Inhibit", "ss", "game", "playing").has_value());
    EXPECT_TRUE(idle->inhibited());
    client.reset();
    ASSERT_TRUE(pump_until([&] { return !idle->inhibited(); }));
    EXPECT_EQ(changes, 4U);
}

TEST_F(IdleBusTest, SimulatedActivityIsReported) {
    ASSERT_TRUE(call("SimulateUserActivity", nullptr).has_value());
    EXPECT_EQ(activity, 1U);
}

TEST_F(IdleBusTest, PlayingMprisPlayerNamesItsProcess) {
    static const sd_bus_vtable vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_PROPERTY("PlaybackStatus", "s", playback, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_VTABLE_END};
    sd_bus_slot *raw = nullptr;
    ASSERT_GE(sd_bus_add_object_vtable(client->native_handle(), &raw, "/org/mpris/MediaPlayer2",
                                       "org.mpris.MediaPlayer2.Player", vtable, this),
              0);
    BusSlot object(raw, sd_bus_slot_unref);
    ASSERT_GE(sd_bus_request_name_async(client->native_handle(), nullptr,
                                        "org.mpris.MediaPlayer2.test", 0, nullptr, nullptr),
              0);
    client->refresh_events();
    ASSERT_TRUE(pump_until([&] { return idle->playing().contains(getpid()); }));

    status = "Paused";
    ASSERT_GE(sd_bus_emit_properties_changed(client->native_handle(), "/org/mpris/MediaPlayer2",
                                             "org.mpris.MediaPlayer2.Player", "PlaybackStatus",
                                             nullptr),
              0);
    client->refresh_events();
    ASSERT_TRUE(pump_until([&] { return idle->playing().empty(); }));

    status = "Playing";
    ASSERT_GE(sd_bus_emit_properties_changed(client->native_handle(), "/org/mpris/MediaPlayer2",
                                             "org.mpris.MediaPlayer2.Player", "PlaybackStatus",
                                             nullptr),
              0);
    client->refresh_events();
    ASSERT_TRUE(pump_until([&] { return !idle->playing().empty(); }));
    object.reset();
    client.reset();
    ASSERT_TRUE(pump_until([&] { return idle->playing().empty(); }));
}

} // namespace
