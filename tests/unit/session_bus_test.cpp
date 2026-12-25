#include "media_playback.hpp"
#include "session_bus.hpp"
#include "session_preferences.hpp"
#include "session_systemd.hpp"
#include "test_dbus_daemon.hpp"
#include "test_directory.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-server-core.h>

namespace {
using namespace std::chrono_literals;
using seaside::BusError;
using seaside::BusReply;
using seaside::ServiceFailure;
using seaside::ServiceReport;
using seaside::SessionBus;
using seaside::SystemdUserProbe;
using seaside::test::PrivateDaemon;
bool fail_bus_wakes = false;
bool fail_bus_timer_updates = false;

struct Descriptor {
    int value = -1;
    ~Descriptor() {
        if (value >= 0) {
            close(value);
        }
    }
};

template <class Value>
void expect_error(const std::expected<Value, BusError> &result, BusError expected) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), expected);
}

class SessionBusTest : public testing::Test {
  protected:
    seaside::test::Directory directory;
    std::string address;
    std::unique_ptr<PrivateDaemon> daemon;
    wl_event_loop *loop = nullptr;
    std::unique_ptr<SessionBus> bus;
    std::unique_ptr<SessionBus> service;
    sd_bus_slot *service_slot = nullptr;
    std::vector<sd_bus_message *> held;
    std::string service_name;

    void SetUp() override {
        RecordProperty("part", "3");
        RecordProperty("requirement", "spec-3.1-sd-bus-external-loop");
        address = "unix:path=" + (directory.path() / "bus").string();
        daemon = std::make_unique<PrivateDaemon>(address);
        loop = wl_event_loop_create();
        ASSERT_NE(loop, nullptr);
    }
    void TearDown() override {
        fail_bus_wakes = false;
        fail_bus_timer_updates = false;
        for (auto *message : held) {
            sd_bus_message_unref(message);
        }
        held.clear();
        sd_bus_slot_unref(service_slot);
        service.reset();
        bus.reset();
        wl_event_loop_destroy(loop);
        daemon.reset();
    }
    bool pump_until(const std::function<bool()> &predicate,
                    std::chrono::milliseconds timeout = 2s) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!predicate()) {
            if (std::chrono::steady_clock::now() >= deadline ||
                wl_event_loop_dispatch(loop, 10) < 0) {
                return false;
            }
        }
        return true;
    }
    bool connect(SessionBus::Limits limits = {}) {
        auto result = SessionBus::connect(loop, address, limits);
        if (!result) {
            return false;
        }
        bus = std::move(*result);
        return pump_until([&] { return bus->ready(); });
    }
    static int hold(sd_bus_message *message, void *data, sd_bus_error *) noexcept {
        auto *test = static_cast<SessionBusTest *>(data);
        auto *reference = sd_bus_message_ref(message);
        try {
            test->held.push_back(reference);
            return 1;
        } catch (...) {
            sd_bus_message_unref(reference);
            return -ENOMEM;
        }
    }
    static int ping(sd_bus_message *message, void *, sd_bus_error *) noexcept {
        return sd_bus_reply_method_return(message, "s", "pong");
    }
    bool start_service() {
        auto result = SessionBus::connect(loop, address);
        if (!result) {
            return false;
        }
        service = std::move(*result);
        if (!pump_until([&] { return service->ready(); })) {
            return false;
        }
        const char *name = nullptr;
        if (sd_bus_get_unique_name(service->native_handle(), &name) < 0) {
            return false;
        }
        service_name = name;
        static const sd_bus_vtable table[]{
            SD_BUS_VTABLE_START(0),
            SD_BUS_METHOD("Ping", "", "s", ping, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Hold", "", "s", hold, SD_BUS_VTABLE_UNPRIVILEGED), SD_BUS_VTABLE_END};
        return sd_bus_add_object_vtable(service->native_handle(), &service_slot,
                                        "/org/seaside/Test", "org.seaside.Test", table, this) >= 0;
    }
    std::expected<SessionBus::CallId, BusError> request(const char *method,
                                                        SessionBus::Callback callback,
                                                        std::chrono::microseconds timeout = 1s) {
        sd_bus_message *message = nullptr;
        const int created =
            sd_bus_message_new_method_call(bus->native_handle(), &message, service_name.c_str(),
                                           "/org/seaside/Test", "org.seaside.Test", method);
        if (created < 0) {
            ADD_FAILURE() << "message creation: " << created;
            return std::unexpected(BusError::system);
        }
        auto result = bus->call(message, timeout, std::move(callback));
        sd_bus_message_unref(message);
        return result;
    }
    void release_held() {
        for (auto *message : held) {
            EXPECT_GE(sd_bus_reply_method_return(message, "s", "late"), 0);
            sd_bus_message_unref(message);
        }
        held.clear();
    }
};

struct FakeMediaPlayer {
    static constexpr auto path = "/org/mpris/MediaPlayer2";
    static constexpr auto interface = "org.mpris.MediaPlayer2.Player";

    std::unique_ptr<SessionBus> bus;
    sd_bus_slot *slot = nullptr;
    const char *status = "Paused";
    bool can_control = true;
    bool can_next = true;
    bool can_previous = true;
    bool named = false;
    std::vector<std::string> calls;

    ~FakeMediaPlayer() { sd_bus_slot_unref(slot); }

    static int get_property(sd_bus *, const char *, const char *, const char *name,
                            sd_bus_message *reply, void *data, sd_bus_error *) {
        const auto &player = *static_cast<FakeMediaPlayer *>(data);
        const std::string_view property(name);
        if (property == "PlaybackStatus")
            return sd_bus_message_append(reply, "s", player.status);
        const bool supported = property == "CanGoNext"       ? player.can_next
                               : property == "CanGoPrevious" ? player.can_previous
                                                             : player.can_control;
        return sd_bus_message_append(reply, "b", static_cast<int>(supported));
    }

    static int call(sd_bus_message *message, void *data, sd_bus_error *) {
        static_cast<FakeMediaPlayer *>(data)->calls.emplace_back(
            sd_bus_message_get_member(message));
        return sd_bus_reply_method_return(message, "");
    }

    bool start(wl_event_loop *loop, std::string_view address, const char *name) {
        static const sd_bus_vtable vtable[]{
            SD_BUS_VTABLE_START(0),
            SD_BUS_PROPERTY("PlaybackStatus", "s", get_property, 0,
                            SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
            SD_BUS_PROPERTY("CanControl", "b", get_property, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("CanPlay", "b", get_property, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
            SD_BUS_PROPERTY("CanPause", "b", get_property, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
            SD_BUS_PROPERTY("CanGoNext", "b", get_property, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
            SD_BUS_PROPERTY("CanGoPrevious", "b", get_property, 0,
                            SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
            SD_BUS_METHOD("PlayPause", "", "", call, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Previous", "", "", call, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Next", "", "", call, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_VTABLE_END};
        auto connection = SessionBus::connect(loop, address);
        if (!connection)
            return false;
        bus = std::move(*connection);
        return sd_bus_add_object_vtable(bus->native_handle(), &slot, path, interface, vtable,
                                        this) >= 0 &&
               sd_bus_request_name_async(
                   bus->native_handle(), nullptr, name, 0,
                   [](sd_bus_message *reply, void *data, sd_bus_error *) {
                       static_cast<FakeMediaPlayer *>(data)->named =
                           sd_bus_message_is_method_error(reply, nullptr) == 0;
                       return 0;
                   },
                   this) >= 0 &&
               bus->refresh_events();
    }

    bool set_status(const char *value) {
        status = value;
        return sd_bus_emit_properties_changed(bus->native_handle(), path, interface,
                                              "PlaybackStatus", nullptr) >= 0 &&
               bus->refresh_events();
    }
};

TEST_F(SessionBusTest, PlaybackChoosesOneEligiblePlayerUsingStatusActivityAndStableTies) {
    using seaside::PlaybackAction;
    ASSERT_TRUE(connect());
    auto playback = seaside::MediaPlayback::start(*bus);
    ASSERT_TRUE(playback);
    playback->invoke(PlaybackAction::next);
    ASSERT_TRUE(pump_until([&] { return bus->pending() == 0; }));
    EXPECT_TRUE(bus->ready());

    FakeMediaPlayer alpha, beta;
    ASSERT_TRUE(beta.start(loop, address, "org.mpris.MediaPlayer2.Beta"));
    ASSERT_TRUE(alpha.start(loop, address, "org.mpris.MediaPlayer2.Alpha"));
    ASSERT_TRUE(pump_until([&] { return alpha.named && beta.named; }));
    playback->invoke(PlaybackAction::play_pause);
    ASSERT_TRUE(pump_until([&] { return alpha.calls.size() + beta.calls.size() == 1; }));
    EXPECT_EQ(alpha.calls, std::vector<std::string>{"PlayPause"});
    EXPECT_TRUE(beta.calls.empty());

    ASSERT_TRUE(beta.set_status("Playing"));
    playback->invoke(PlaybackAction::previous);
    ASSERT_TRUE(pump_until([&] { return alpha.calls.size() + beta.calls.size() == 2; }));
    EXPECT_EQ(beta.calls, std::vector<std::string>{"Previous"});

    // Playing takes priority over the more recently active paused player.
    ASSERT_TRUE(alpha.set_status("Playing"));
    ASSERT_TRUE(beta.set_status("Paused"));
    playback->invoke(PlaybackAction::play_pause);
    ASSERT_TRUE(pump_until([&] { return alpha.calls.size() + beta.calls.size() == 3; }));
    EXPECT_EQ(alpha.calls, (std::vector<std::string>{"PlayPause", "PlayPause"}));

    // A later playback transition makes Beta the newer paused player.
    ASSERT_TRUE(alpha.set_status("Paused"));
    ASSERT_TRUE(pump_until([&] { return bus->pending() == 0; }));
    ASSERT_TRUE(beta.set_status("Stopped"));
    playback->invoke(PlaybackAction::next);
    ASSERT_TRUE(pump_until([&] { return alpha.calls.size() + beta.calls.size() == 4; }));
    EXPECT_EQ(beta.calls, (std::vector<std::string>{"Previous", "Next"}));

    beta.can_next = false;
    ASSERT_TRUE(beta.set_status("Playing"));
    playback->invoke(PlaybackAction::next);
    ASSERT_TRUE(pump_until([&] { return alpha.calls.size() + beta.calls.size() == 5; }));
    ASSERT_EQ(alpha.calls.size(), 3U);
    EXPECT_EQ(alpha.calls.back(), "Next");
    alpha.can_next = false;
    playback->invoke(PlaybackAction::next);
    ASSERT_TRUE(pump_until([&] { return bus->pending() == 0; }));
    EXPECT_EQ(alpha.calls.size() + beta.calls.size(), 5U);
    EXPECT_EQ(bus->callback_failures(), 0U);
}

TEST_F(SessionBusTest, SettingsPortalPublishesAndChangesAppearancePreference) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    constexpr auto name = "org.freedesktop.impl.portal.desktop.seaside";
    constexpr auto gtk_name = "org.freedesktop.impl.portal.desktop.gtk";
    constexpr auto path = "/org/freedesktop/portal/desktop";
    constexpr auto interface = "org.freedesktop.impl.portal.Settings";
    constexpr auto appearance = "org.freedesktop.appearance";
    auto gtk = SessionBus::connect(loop, address);
    ASSERT_TRUE(gtk);
    ASSERT_TRUE(pump_until([&] { return (*gtk)->ready(); }));
    auto *gtk_bus = (*gtk)->native_handle();
    ASSERT_GE(sd_bus_request_name(gtk_bus, gtk_name, 0), 0);
    static const sd_bus_vtable gtk_vtable[]{
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD(
            "Read", "ss", "v",
            [](sd_bus_message *message, void *, sd_bus_error *) {
                const char *space = nullptr;
                const char *key = nullptr;
                if (sd_bus_message_read(message, "ss", &space, &key) <= 0) {
                    return -EINVAL;
                }
                EXPECT_STREQ(space, "org.gnome.desktop.interface");
                EXPECT_STREQ(key, "gtk-theme");
                return sd_bus_reply_method_return(message, "v", "s", "mock GTK theme");
            },
            SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD(
            "ReadAll", "as", "a{sa{sv}}",
            [](sd_bus_message *message, void *, sd_bus_error *) {
                if (sd_bus_message_enter_container(message, 'a', "s") <= 0) {
                    return -EINVAL;
                }
                const char *pattern = nullptr;
                EXPECT_GT(sd_bus_message_read(message, "s", &pattern), 0);
                EXPECT_STREQ(pattern, "org.freedesktop.*");
                EXPECT_GT(sd_bus_message_read(message, "s", &pattern), 0);
                EXPECT_STREQ(pattern, "org.gnome.desktop.interface");
                return sd_bus_reply_method_return(
                    message, "a{sa{sv}}", 2, "org.freedesktop.appearance", 2, "color-scheme", "u",
                    2U, "contrast", "u", 1U, "org.gnome.desktop.interface", 2, "cursor-theme", "s",
                    "mock cursors", "gtk-theme", "s", "mock GTK theme");
            },
            SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END};
    sd_bus_slot *backend = nullptr;
    ASSERT_GE(sd_bus_add_object_vtable(gtk_bus, &backend, path, interface, gtk_vtable, nullptr), 0);
    const std::unique_ptr<sd_bus_slot, decltype(&sd_bus_slot_unref)> backend_slot(
        backend, sd_bus_slot_unref);
    auto settings =
        seaside::SettingsPortal::start(*service, {seaside::ColorScheme::dark, "Seaside", 24});
    ASSERT_TRUE(settings);
    ASSERT_TRUE(pump_until([&] { return service->pending() == 0; }));
    const auto read = [&](unsigned expected) {
        sd_bus_message *message = nullptr;
        ASSERT_GE(sd_bus_message_new_method_call(bus->native_handle(), &message, name, path,
                                                 interface, "Read"),
                  0);
        const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> request(
            message, sd_bus_message_unref);
        ASSERT_GE(sd_bus_message_append(message, "ss", appearance, "color-scheme"), 0);
        bool received = false;
        ASSERT_TRUE(bus->call(message, 1s, [&](const BusReply &reply) {
            received = true;
            EXPECT_EQ(reply.error, BusError::none);
            unsigned color = 0;
            EXPECT_GT(sd_bus_message_read(reply.message, "v", "u", &color), 0);
            EXPECT_EQ(color, expected);
        }));
        ASSERT_TRUE(pump_until([&] { return received; }));
    };
    read(1);

    sd_bus_message *theme = nullptr;
    ASSERT_GE(
        sd_bus_message_new_method_call(bus->native_handle(), &theme, name, path, interface, "Read"),
        0);
    const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> theme_request(
        theme, sd_bus_message_unref);
    ASSERT_GE(sd_bus_message_append(theme, "ss", "org.gnome.desktop.interface", "gtk-theme"), 0);
    bool theme_received = false;
    ASSERT_TRUE(bus->call(theme, 1s, [&](const BusReply &reply) {
        theme_received = true;
        ASSERT_EQ(reply.error, BusError::none);
        const char *value = nullptr;
        ASSERT_GT(sd_bus_message_read(reply.message, "v", "s", &value), 0);
        EXPECT_STREQ(value, "mock GTK theme");
    }));
    ASSERT_TRUE(pump_until([&] { return theme_received; }));

    sd_bus_message *all = nullptr;
    ASSERT_GE(sd_bus_message_new_method_call(bus->native_handle(), &all, name, path, interface,
                                             "ReadAll"),
              0);
    const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> all_request(
        all, sd_bus_message_unref);
    ASSERT_GE(
        sd_bus_message_append(all, "as", 2, "org.freedesktop.*", "org.gnome.desktop.interface"), 0);
    bool received = false;
    ASSERT_TRUE(bus->call(all, 1s, [&](const BusReply &reply) {
        received = true;
        ASSERT_EQ(reply.error, BusError::none);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'a', "{sa{sv}}"), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sa{sv}"), 0);
        const char *space = nullptr;
        ASSERT_GT(sd_bus_message_read(reply.message, "s", &space), 0);
        EXPECT_STREQ(space, appearance);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'a', "{sv}"), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
        const char *key = nullptr;
        unsigned color = 0;
        ASSERT_GT(sd_bus_message_read(reply.message, "sv", &key, "u", &color), 0);
        EXPECT_STREQ(key, "color-scheme");
        EXPECT_EQ(color, 1U);
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
        unsigned contrast = 0;
        ASSERT_GT(sd_bus_message_read(reply.message, "sv", &key, "u", &contrast), 0);
        EXPECT_STREQ(key, "contrast");
        EXPECT_EQ(contrast, 1U);
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        EXPECT_EQ(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sa{sv}"), 0);
        ASSERT_GT(sd_bus_message_read(reply.message, "s", &space), 0);
        EXPECT_STREQ(space, "org.gnome.desktop.interface");
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'a', "{sv}"), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
        // The session's cursor replaces the GTK backend's.
        const char *value = nullptr;
        ASSERT_GT(sd_bus_message_read(reply.message, "sv", &key, "s", &value), 0);
        EXPECT_STREQ(key, "cursor-theme");
        EXPECT_STREQ(value, "Seaside");
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
        int size = 0;
        ASSERT_GT(sd_bus_message_read(reply.message, "sv", &key, "i", &size), 0);
        EXPECT_STREQ(key, "cursor-size");
        EXPECT_EQ(size, 24);
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        ASSERT_GT(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
        ASSERT_GT(sd_bus_message_read(reply.message, "sv", &key, "s", &value), 0);
        EXPECT_STREQ(key, "gtk-theme");
        EXPECT_STREQ(value, "mock GTK theme");
        ASSERT_GE(sd_bus_message_exit_container(reply.message), 0);
        EXPECT_EQ(sd_bus_message_enter_container(reply.message, 'e', "sv"), 0);
    }));
    ASSERT_TRUE(pump_until([&] { return received; }));

    struct Changes {
        unsigned scheme = 0;
        unsigned contrast = 0;
        unsigned count = 0;
        std::string cursor;
    } changed;
    sd_bus_slot *match = nullptr;
    ASSERT_GE(sd_bus_add_match(
                  bus->native_handle(), &match,
                  "type='signal',sender='org.freedesktop.impl.portal.desktop.seaside',"
                  "interface='org.freedesktop.impl.portal.Settings',"
                  "member='SettingChanged'",
                  [](sd_bus_message *message, void *data, sd_bus_error *) {
                      const char *space = nullptr;
                      const char *key = nullptr;
                      unsigned value = 0;
                      auto &changes = *static_cast<Changes *>(data);
                      const char *cursor = nullptr;
                      if (sd_bus_message_read(message, "ssv", &space, &key, "s", &cursor) > 0) {
                          EXPECT_STREQ(space, "org.gnome.desktop.interface");
                          EXPECT_STREQ(key, "cursor-theme");
                          changes.cursor = cursor;
                          return 0;
                      }
                      sd_bus_message_rewind(message, true);
                      if (sd_bus_message_read(message, "ssv", &space, &key, "u", &value) > 0) {
                          EXPECT_STREQ(space, "org.freedesktop.appearance");
                          ++changes.count;
                          if (std::string_view(key) == "color-scheme") {
                              changes.scheme = value;
                          } else {
                              EXPECT_STREQ(key, "contrast");
                              changes.contrast = value;
                          }
                      }
                      return 0;
                  },
                  &changed),
              0);
    const std::unique_ptr<sd_bus_slot, decltype(&sd_bus_slot_unref)> signal(match,
                                                                            sd_bus_slot_unref);
    ASSERT_GE(sd_bus_emit_signal(gtk_bus, path, interface, "SettingChanged", "ssv", appearance,
                                 "color-scheme", "u", 2U),
              0);
    ASSERT_GE(sd_bus_emit_signal(gtk_bus, path, interface, "SettingChanged", "ssv", appearance,
                                 "contrast", "u", 1U),
              0);
    ASSERT_GE(sd_bus_emit_signal(gtk_bus, path, interface, "SettingChanged", "ssv",
                                 "org.gnome.desktop.interface", "cursor-theme", "s", "ignored"),
              0);
    ASSERT_TRUE((*gtk)->refresh_events());
    ASSERT_TRUE(pump_until([&] { return changed.contrast == 1; }));
    EXPECT_EQ(changed.count, 1U);
    EXPECT_EQ(changed.scheme, 0U);

    settings->set({seaside::ColorScheme::light, "Seaside", 24});
    ASSERT_TRUE(pump_until([&] { return changed.scheme != 0; }));
    EXPECT_EQ(changed.scheme, 2U);
    EXPECT_EQ(changed.count, 2U);
    EXPECT_EQ(changed.cursor, "");
    read(2);

    settings->set({seaside::ColorScheme::light, "Other", 24});
    ASSERT_TRUE(pump_until([&] { return !changed.cursor.empty(); }));
    EXPECT_EQ(changed.cursor, "Other");
    EXPECT_EQ(changed.count, 2U);
}

class PowerProfilesTest : public SessionBusTest {
  protected:
    static constexpr auto name = "org.freedesktop.UPower.PowerProfiles";

    std::string effective = "balanced";
    unsigned questions = 0;
    unsigned writes = 0;
    bool deny = false;
    std::optional<std::string> saved_address;
    std::vector<seaside::PowerProfiles::Status> changes;
    std::unique_ptr<seaside::PowerProfiles> profiles;

    void SetUp() override {
        SessionBusTest::SetUp();
        if (const auto *value = getenv("DBUS_SYSTEM_BUS_ADDRESS")) {
            saved_address = value;
        }
        ASSERT_EQ(setenv("DBUS_SYSTEM_BUS_ADDRESS", address.c_str(), 1), 0);
        profiles = std::make_unique<seaside::PowerProfiles>(
            loop, [this] { changes.push_back(profiles->status()); }, 50ms);
    }
    void TearDown() override {
        profiles.reset();
        saved_address ? setenv("DBUS_SYSTEM_BUS_ADDRESS", saved_address->c_str(), 1)
                      : unsetenv("DBUS_SYSTEM_BUS_ADDRESS");
        SessionBusTest::TearDown();
    }

    // Starts a power profile service on the private bus.
    void start_daemon() {
        ASSERT_TRUE(start_service());
        ASSERT_GE(sd_bus_add_filter(service->native_handle(), nullptr, answer, this), 0);
        bool owned = false;
        ASSERT_GE(sd_bus_request_name_async(
                      service->native_handle(), nullptr, name, 0,
                      [](sd_bus_message *message, void *data, sd_bus_error *) {
                          unsigned result = 0;
                          *static_cast<bool *>(data) =
                              sd_bus_message_read(message, "u", &result) > 0 && result == 1;
                          return 1;
                      },
                      &owned),
                  0);
        ASSERT_TRUE(service->refresh_events());
        ASSERT_TRUE(pump_until([&] { return owned; }, 20s));
    }
    void stop_daemon() {
        service_slot = sd_bus_slot_unref(service_slot);
        service.reset();
    }
    static int answer(sd_bus_message *message, void *data, sd_bus_error *) {
        auto &test = *static_cast<PowerProfilesTest *>(data);
        constexpr auto properties = "org.freedesktop.DBus.Properties";
        if (sd_bus_message_is_method_call(message, properties, "GetAll") > 0) {
            ++test.questions;
            return sd_bus_reply_method_return(
                message, "a{sv}", 2, "ActiveProfile", "s", test.effective.c_str(), "Profiles",
                "aa{sv}", 2, 1, "Profile", "s", "power-saver", 1, "Profile", "s", "balanced");
        }
        if (sd_bus_message_is_method_call(message, properties, "Set") > 0) {
            const char *interface = nullptr;
            const char *key = nullptr;
            const char *value = nullptr;
            if (sd_bus_message_read(message, "ssv", &interface, &key, "s", &value) <= 0) {
                return -EINVAL;
            }
            EXPECT_STREQ(interface, name);
            EXPECT_STREQ(key, "ActiveProfile");
            EXPECT_EQ(sd_bus_message_get_allow_interactive_authorization(message), 0);
            if (test.deny) {
                return sd_bus_reply_method_errorf(message, SD_BUS_ERROR_ACCESS_DENIED,
                                                  "Profile change denied");
            }
            test.effective = value;
            ++test.writes;
            return sd_bus_reply_method_return(message, "");
        }
        return 0;
    }
    // Another program selects a profile, and the service announces it.
    void select_elsewhere(const char *profile) {
        effective = profile;
        ASSERT_GE(sd_bus_emit_signal(service->native_handle(),
                                     "/org/freedesktop/UPower/PowerProfiles",
                                     "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                     "sa{sv}as", name, 1, "ActiveProfile", "s", profile, 0),
                  0);
        ASSERT_TRUE(service->refresh_events());
    }
    bool reports(std::string_view state, std::optional<std::string> profile) {
        return pump_until(
            [&] {
                return profiles->status().state == state && profiles->status().effective == profile;
            },
            20s);
    }
    bool stays_quiet(std::chrono::milliseconds time) {
        const auto before = std::pair(questions, changes.size());
        return !pump_until([&] { return std::pair(questions, changes.size()) != before; }, time);
    }
};

TEST_F(PowerProfilesTest, RespectsAvailabilityAndExplicitPolicy) {
    start_daemon();
    EXPECT_TRUE(stays_quiet(50ms));
    profiles->set_active(true);
    ASSERT_TRUE(reports("system", "balanced"));
    EXPECT_EQ(writes, 0U);
    ASSERT_EQ(changes.size(), 1U);
    EXPECT_EQ(changes.back(), profiles->status());
    profiles->configure(seaside::PowerProfile::performance);
    EXPECT_EQ(changes.size(), 1U);
    ASSERT_TRUE(reports("unsupported", "balanced"));
    EXPECT_EQ(writes, 0U);
    ASSERT_EQ(changes.size(), 2U);
    EXPECT_EQ(changes.back(), profiles->status());

    profiles->configure(seaside::PowerProfile::saver);
    EXPECT_EQ(changes.size(), 2U);
    ASSERT_TRUE(reports("applied", "saver"));
    EXPECT_EQ(effective, "power-saver");
    EXPECT_EQ(writes, 1U);
    ASSERT_EQ(changes.size(), 3U);
    EXPECT_EQ(changes.back(), profiles->status());
    select_elsewhere("balanced");
    ASSERT_TRUE(reports("changed-externally", "balanced"));
    EXPECT_EQ(writes, 1U);

    profiles->configure(std::nullopt);
    ASSERT_TRUE(reports("system", "balanced"));
    const auto known = changes.size();
    deny = true;
    profiles->configure(seaside::PowerProfile::saver);
    ASSERT_TRUE(reports("denied", "balanced"));
    EXPECT_TRUE(stays_quiet(100ms) || stays_quiet(100ms));
    EXPECT_EQ(profiles->status().state, "denied");
    EXPECT_EQ(writes, 1U);
    ASSERT_EQ(changes.size(), known + 1);
    EXPECT_EQ(changes.back(), profiles->status());
}

TEST_F(PowerProfilesTest, FollowsAnnouncedChangesWithoutAskingAgain) {
    start_daemon();
    profiles->set_active(true);
    ASSERT_TRUE(reports("system", "balanced"));
    // Longer than any pause between attempts, so nothing asks regularly.
    EXPECT_TRUE(stays_quiet(500ms));
    EXPECT_EQ(questions, 1U);
    // Also on another virtual terminal.
    profiles->set_active(false);
    select_elsewhere("power-saver");
    ASSERT_TRUE(reports("system", "saver"));
    profiles->set_active(true);
    EXPECT_TRUE(stays_quiet(100ms));
    EXPECT_EQ(questions, 2U);
}

TEST_F(PowerProfilesTest, SelectsAProfileOnlyWhileTheSessionIsActive) {
    start_daemon();
    profiles->set_active(true);
    ASSERT_TRUE(reports("system", "balanced"));
    profiles->set_active(false);
    profiles->configure(seaside::PowerProfile::saver);
    ASSERT_TRUE(pump_until([&] { return questions == 2; }, 20s));
    EXPECT_TRUE(stays_quiet(100ms));
    EXPECT_EQ(profiles->status().state, "checking");
    EXPECT_EQ(writes, 0U);
    profiles->set_active(true);
    ASSERT_TRUE(reports("applied", "saver"));
    EXPECT_EQ(writes, 1U);
}

TEST_F(PowerProfilesTest, NoticesWhenTheServiceComesAndGoes) {
    profiles->set_active(true);
    ASSERT_TRUE(reports("unavailable", std::nullopt));
    // Nothing asks again until the bus announces the service.
    EXPECT_TRUE(stays_quiet(300ms));
    start_daemon();
    ASSERT_TRUE(reports("system", "balanced"));
    stop_daemon();
    ASSERT_TRUE(reports("unavailable", std::nullopt));
    start_daemon();
    ASSERT_TRUE(reports("system", "balanced"));
    profiles->configure(seaside::PowerProfile::saver);
    ASSERT_TRUE(reports("applied", "saver"));
    effective = "balanced";
    stop_daemon();
    ASSERT_TRUE(reports("unavailable", std::nullopt));
    start_daemon();
    ASSERT_TRUE(reports("applied", "saver"));
    EXPECT_EQ(writes, 2U);
}

TEST_F(PowerProfilesTest, ConnectsAgainAfterTheBusWasLost) {
    start_daemon();
    profiles->configure(seaside::PowerProfile::saver);
    profiles->set_active(true);
    ASSERT_TRUE(reports("applied", "saver"));
    daemon->stop();
    ASSERT_TRUE(reports("unavailable", std::nullopt));
    stop_daemon();
    daemon.reset();
    effective = "balanced";
    std::filesystem::remove(directory.path() / "bus");
    daemon = std::make_unique<PrivateDaemon>(address);
    start_daemon();
    ASSERT_TRUE(reports("applied", "saver"));
    EXPECT_EQ(writes, 2U);
    profiles->stop();
    EXPECT_TRUE(stays_quiet(200ms));
}

class SystemdUserProbeTest : public SessionBusTest {
  protected:
    enum class VersionReply { valid, wrong_type, access_denied, held };
    VersionReply version_reply = VersionReply::valid;
    unsigned version_requests = 0;
    bool manager_named = false;

    bool prepare_manager() {
        if (!start_service()) {
            return false;
        }
        return sd_bus_add_filter(service->native_handle(), nullptr, get_version, this) >= 0;
    }

    bool register_manager() {
        if (sd_bus_request_name_async(service->native_handle(), nullptr, "org.freedesktop.systemd1",
                                      0, name_acquired, this) < 0) {
            return false;
        }
        return pump_until([&] { return manager_named; });
    }

    bool start_manager() { return prepare_manager() && register_manager(); }

    static int name_acquired(sd_bus_message *message, void *data, sd_bus_error *) noexcept {
        std::uint32_t result = 0;
        static_cast<SystemdUserProbeTest *>(data)->manager_named =
            sd_bus_message_read(message, "u", &result) > 0 && result == 1;
        return 1;
    }

    static int get_version(sd_bus_message *message, void *data, sd_bus_error *) {
        if (sd_bus_message_is_method_call(message, "org.freedesktop.DBus.Properties", "Get") <= 0) {
            return 0;
        }
        auto &test = *static_cast<SystemdUserProbeTest *>(data);
        ++test.version_requests;
        EXPECT_STREQ(sd_bus_message_get_path(message), "/org/freedesktop/systemd1");
        EXPECT_EQ(sd_bus_message_get_auto_start(message), 0);
        EXPECT_EQ(sd_bus_message_get_allow_interactive_authorization(message), 0);
        const char *interface = nullptr;
        const char *property = nullptr;
        if (sd_bus_message_read(message, "ss", &interface, &property) <= 0) {
            return -EINVAL;
        }
        EXPECT_STREQ(interface, "org.freedesktop.systemd1.Manager");
        EXPECT_STREQ(property, "Version");
        switch (test.version_reply) {
        case VersionReply::valid:
            return sd_bus_reply_method_return(message, "v", "s", "262-test");
        case VersionReply::wrong_type:
            return sd_bus_reply_method_return(message, "v", "u", 262U);
        case VersionReply::access_denied:
            return sd_bus_reply_method_errorf(message, SD_BUS_ERROR_ACCESS_DENIED, "test denial");
        case VersionReply::held:
            return hold(message, static_cast<SessionBusTest *>(&test), nullptr);
        }
        return -EINVAL;
    }
};

TEST_F(SystemdUserProbeTest, ReadsTheManagerAndChecksRealBusCredentialsAsynchronously) {
    ASSERT_TRUE(start_manager());
    auto connected = SessionBus::connect(loop, address);
    ASSERT_TRUE(connected);
    bus = std::move(*connected);
    EXPECT_FALSE(bus->ready());
    std::optional<ServiceReport> outcome;
    std::unique_ptr<SystemdUserProbe> probe;
    auto started = SystemdUserProbe::start(*bus, geteuid(), [&](ServiceReport result) {
        outcome = result;
        probe.reset();
    });
    ASSERT_TRUE(started);
    probe = std::move(*started);
    EXPECT_FALSE(outcome);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::none);
    EXPECT_FALSE(probe);
    EXPECT_EQ(version_requests, 1U);
    EXPECT_EQ(bus->pending(), 0U);
}

TEST_F(SystemdUserProbeTest, RejectsAManagerOwnedByAnotherUid) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_manager());
    std::optional<ServiceReport> outcome;
    const uid_t other_uid = geteuid() == 0 ? 1 : 0;
    auto probe =
        SystemdUserProbe::start(*bus, other_uid, [&](ServiceReport result) { outcome = result; });
    ASSERT_TRUE(probe);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::wrong_environment);
    EXPECT_EQ(version_requests, 1U);
}

TEST_F(SystemdUserProbeTest, ReportsAMissingManager) {
    ASSERT_TRUE(connect());
    std::optional<ServiceReport> outcome;
    auto probe =
        SystemdUserProbe::start(*bus, geteuid(), [&](ServiceReport result) { outcome = result; });
    ASSERT_TRUE(probe);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::missing);
    EXPECT_LT(outcome->native_error, 0);
}

TEST_F(SystemdUserProbeTest, RetriesWhenTheManagerRegistersAfterTheFirstRequest) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(prepare_manager());
    std::optional<ServiceReport> outcome;
    auto probe =
        SystemdUserProbe::start(*bus, geteuid(), [&](ServiceReport result) { outcome = result; });
    ASSERT_TRUE(probe);
    ASSERT_EQ(bus->pending(), 1U);
    // Drain the first reply while the well-known name is still unowned.
    ASSERT_TRUE(pump_until([&] { return bus->pending() == 0; }));
    ASSERT_FALSE(outcome);
    ASSERT_TRUE(register_manager());
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::none);
    EXPECT_EQ(version_requests, 1U);
}

TEST_F(SystemdUserProbeTest, DestructionCancelsTheArmedRegistrationRetry) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(prepare_manager());
    unsigned completions = 0;
    auto probe = SystemdUserProbe::start(*bus, geteuid(), [&](ServiceReport) { ++completions; });
    ASSERT_TRUE(probe);
    ASSERT_EQ(bus->pending(), 1U);
    ASSERT_TRUE(pump_until([&] { return bus->pending() == 0; }));
    ASSERT_EQ(completions, 0U);
    probe->reset();
    ASSERT_TRUE(register_manager());
    const auto observation_end = std::chrono::steady_clock::now() + 200ms;
    ASSERT_TRUE(pump_until([&] { return std::chrono::steady_clock::now() >= observation_end; }));
    EXPECT_EQ(completions, 0U);
    EXPECT_EQ(version_requests, 0U);
    EXPECT_EQ(bus->pending(), 0U);
}

TEST_F(SystemdUserProbeTest, OverdueRegistrationRetryTimesOutAndCanDestroyTheProbe) {
    ASSERT_TRUE(connect());
    std::optional<ServiceReport> outcome;
    std::unique_ptr<SystemdUserProbe> probe;
    auto started = SystemdUserProbe::start(
        *bus, geteuid(),
        [&](ServiceReport result) {
            probe.reset();
            EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
            outcome = result;
        },
        300ms);
    ASSERT_TRUE(started);
    probe = std::move(*started);
    ASSERT_EQ(bus->pending(), 1U);
    ASSERT_TRUE(pump_until([&] { return bus->pending() == 0; }));
    ASSERT_FALSE(outcome);
    // Stall dispatch so the armed retry is first delivered after the deadline.
    std::this_thread::sleep_for(300ms);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::timeout);
    EXPECT_FALSE(probe);
    EXPECT_EQ(bus->pending(), 0U);
}

TEST_F(SystemdUserProbeTest, RejectsAnIncompatibleVersionAndDistinguishesAccessDenial) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_manager());
    std::optional<ServiceReport> outcome;
    version_reply = VersionReply::wrong_type;
    auto capture = [&](ServiceReport result) { outcome = result; };
    auto incompatible = SystemdUserProbe::start(*bus, geteuid(), capture);
    ASSERT_TRUE(incompatible);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::incompatible);

    version_reply = VersionReply::access_denied;
    outcome.reset();
    auto denied = SystemdUserProbe::start(*bus, geteuid(), capture);
    ASSERT_TRUE(denied);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::activation_failed);
}

TEST_F(SystemdUserProbeTest, TimesOutAndSilentlyCancelsAnUnansweredProbe) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_manager());
    version_reply = VersionReply::held;

    std::optional<ServiceReport> outcome;
    auto capture = [&](ServiceReport result) { outcome = result; };
    auto timed = SystemdUserProbe::start(*bus, geteuid(), capture, 30ms);
    ASSERT_TRUE(timed);
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::timeout);
    EXPECT_EQ(bus->pending(), 0U);
    release_held();

    outcome.reset();
    auto cancelled = SystemdUserProbe::start(*bus, geteuid(), capture);
    ASSERT_TRUE(cancelled);
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    cancelled->reset();
    EXPECT_EQ(bus->pending(), 0U);
    release_held();
    bool ping_completed = false;
    ASSERT_TRUE(request("Ping", [&](const BusReply &) { ping_completed = true; }));
    ASSERT_TRUE(pump_until([&] { return ping_completed; }));
    EXPECT_FALSE(outcome);
}

TEST_F(SystemdUserProbeTest, ReportsLiveBusDisconnect) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_manager());
    version_reply = VersionReply::held;
    std::optional<ServiceReport> outcome;
    auto probe =
        SystemdUserProbe::start(*bus, geteuid(), [&](ServiceReport result) { outcome = result; });
    ASSERT_TRUE(probe);
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    daemon->stop();
    ASSERT_TRUE(pump_until([&] { return outcome.has_value(); }));
    EXPECT_EQ(outcome->failure, ServiceFailure::disconnected);
    EXPECT_EQ(bus->pending(), 0U);
}

TEST_F(SessionBusTest, RejectsInvalidSetupWithoutStartingAConnection) {
    expect_error(SessionBus::connect(nullptr, address), BusError::invalid_arguments);
    expect_error(SessionBus::connect(loop, ""), BusError::invalid_arguments);
    expect_error(SessionBus::connect(loop, "unixexec:path=/bin/true"), BusError::invalid_arguments);
    expect_error(SessionBus::connect(loop, address + ";" + address), BusError::invalid_arguments);
    expect_error(SessionBus::connect(loop, address + std::string(1, '\0') + "ignored"),
                 BusError::invalid_arguments);
    expect_error(SessionBus::connect(loop, address, {.max_pending_calls = 0}),
                 BusError::invalid_arguments);
    expect_error(SessionBus::connect(loop, address, {.dispatch_budget = 0}),
                 BusError::invalid_arguments);
    EXPECT_FALSE(SessionBus::connect(loop, "unix:path=" + (directory.path() / "missing").string()));
}

TEST_F(SessionBusTest, CompletesRealMethodCallsAndReportsRemoteErrorsOnOwnerLoop) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    const auto owner = std::this_thread::get_id();
    unsigned success = 0;
    unsigned errors = 0;
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(std::this_thread::get_id(), owner);
        EXPECT_EQ(reply.error, BusError::none);
        const char *text = nullptr;
        ASSERT_GE(sd_bus_message_read(reply.message, "s", &text), 0);
        EXPECT_STREQ(text, "pong");
        ++success;
    }));
    ASSERT_TRUE(request("Absent", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::remote_error);
        ASSERT_NE(reply.message, nullptr);
        const auto *error = sd_bus_message_get_error(reply.message);
        ASSERT_NE(error, nullptr);
        EXPECT_STREQ(error->name, SD_BUS_ERROR_UNKNOWN_METHOD);
        ++errors;
    }));
    EXPECT_EQ(success, 0U);
    EXPECT_EQ(errors, 0U);
    ASSERT_TRUE(pump_until([&] { return success == 1 && errors == 1; }));
    EXPECT_EQ(bus->pending(), 0U);
    EXPECT_EQ(bus->last_error(), BusError::none);
}

TEST_F(SessionBusTest, EnforcesDeadlinesWithoutBlockingAndIgnoresLateReplies) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    unsigned callbacks = 0;
    ASSERT_TRUE(request(
        "Hold",
        [&](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::timeout);
            ++callbacks;
        },
        20ms));
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    ASSERT_TRUE(pump_until([&] { return callbacks == 1; }));
    EXPECT_EQ(bus->pending(), 0U);
    release_held();
    bool ping_completed = false;
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        ping_completed = true;
    }));
    ASSERT_TRUE(pump_until([&] { return ping_completed; }));
    EXPECT_EQ(callbacks, 1U);
}

TEST_F(SessionBusTest, CallerDeadlineStillExpiresWhenAuthenticationNeverCompletes) {
    Descriptor listener{socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    ASSERT_GE(listener.value, 0);
    const auto socket_path = (directory.path() / "silent").string();
    sockaddr_un endpoint{};
    endpoint.sun_family = AF_UNIX;
    ASSERT_LT(socket_path.size(), sizeof(endpoint.sun_path));
    std::copy(socket_path.begin(), socket_path.end(), endpoint.sun_path);
    ASSERT_EQ(bind(listener.value, reinterpret_cast<const sockaddr *>(&endpoint), sizeof(endpoint)),
              0);
    ASSERT_EQ(listen(listener.value, 1), 0);
    auto connected = SessionBus::connect(loop, "unix:path=" + socket_path);
    ASSERT_TRUE(connected);
    bus = std::move(*connected);
    Descriptor accepted{accept4(listener.value, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)};
    ASSERT_GE(accepted.value, 0);
    EXPECT_FALSE(bus->ready());
    sd_bus_message *message = nullptr;
    ASSERT_GE(sd_bus_message_new_method_call(bus->native_handle(), &message, "org.freedesktop.DBus",
                                             "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                             "ListNames"),
              0);
    unsigned callbacks = 0;
    const auto called = bus->call(message, 20ms, [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::timeout);
        ++callbacks;
    });
    sd_bus_message_unref(message);
    ASSERT_TRUE(called);
    bool other_source_dispatched = false;
    ASSERT_NE(
        wl_event_loop_add_idle(
            loop, [](void *data) { *static_cast<bool *>(data) = true; }, &other_source_dispatched),
        nullptr);
    ASSERT_TRUE(pump_until([&] { return callbacks == 1; }, 500ms));
    EXPECT_TRUE(other_source_dispatched);
    EXPECT_FALSE(bus->ready());
    EXPECT_EQ(bus->pending(), 0U);
}

TEST_F(SessionBusTest, ReplyAfterTheDeadlineCannotReviveACallBeforeTimerDispatch) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    unsigned callbacks = 0;
    ASSERT_TRUE(request(
        "Hold",
        [&](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::timeout);
            ++callbacks;
        },
        20ms));
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    std::this_thread::sleep_for(30ms);
    release_held();
    ASSERT_TRUE(pump_until([&] { return callbacks == 1; }));
    EXPECT_EQ(bus->pending(), 0U);
    bool ping_completed = false;
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        ping_completed = true;
    }));
    ASSERT_TRUE(pump_until([&] { return ping_completed; }));
    EXPECT_EQ(callbacks, 1U);
}

TEST_F(SessionBusTest, CallbackCanCancelAnotherCallSubmitAndReenterTheLoop) {
    ASSERT_TRUE(connect({.dispatch_budget = 1}));
    ASSERT_TRUE(start_service());
    unsigned cancelled_callbacks = 0;
    auto held_call = request("Hold", [&](const BusReply &) { ++cancelled_callbacks; });
    ASSERT_TRUE(held_call);
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    unsigned pings = 0;
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        ++pings;
        EXPECT_TRUE(bus->cancel(*held_call));
        EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
        EXPECT_TRUE(request("Ping", [&](const BusReply &second) {
            EXPECT_EQ(second.error, BusError::none);
            ++pings;
        }));
    }));
    ASSERT_TRUE(pump_until([&] { return pings == 2; }));
    EXPECT_EQ(cancelled_callbacks, 0U);
    EXPECT_EQ(bus->pending(), 0U);
    release_held();
    EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    EXPECT_EQ(cancelled_callbacks, 0U);
}

TEST_F(SessionBusTest, CancelsWithoutDeliveringAndCapacityIsReusable) {
    ASSERT_TRUE(connect({.max_pending_calls = 1}));
    ASSERT_TRUE(start_service());
    unsigned callbacks = 0;
    auto first = request("Hold", [&](const BusReply &) { ++callbacks; });
    ASSERT_TRUE(first);
    expect_error(request("Ping", [&](const BusReply &) { ++callbacks; }), BusError::full);
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    ASSERT_TRUE(bus->cancel(*first));
    expect_error(bus->cancel(*first), BusError::not_found);
    EXPECT_EQ(bus->pending(), 0U);
    release_held();
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        ++callbacks;
    }));
    ASSERT_TRUE(pump_until([&] { return callbacks == 1; }));
}

TEST_F(SessionBusTest, DisconnectCompletesPendingCallsAndKeepsTheWaylandLoopAlive) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    unsigned callbacks = 0;
    ASSERT_TRUE(request("Hold", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::disconnected);
        ++callbacks;
    }));
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    daemon->stop();
    ASSERT_TRUE(pump_until([&] { return callbacks == 1; }));
    ASSERT_TRUE(pump_until([&] { return bus->last_error() == BusError::disconnected; }));
    EXPECT_EQ(bus->pending(), 0U);
    EXPECT_EQ(bus->native_handle(), nullptr);
    EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
}

TEST_F(SessionBusTest, ALostConnectionIsReportedOnceAfterItsCallsHaveFailed) {
    ASSERT_TRUE(start_service());
    ASSERT_TRUE(connect());
    unsigned failed_calls = 0, reports = 0;
    bus->on_lost([&] {
        ++reports;
        EXPECT_EQ(failed_calls, 1U);
        EXPECT_EQ(bus->last_error(), BusError::disconnected);
        bus.reset();
    });
    ASSERT_TRUE(request(
        "Hold",
        [&](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::disconnected);
            ++failed_calls;
        },
        30s));
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    EXPECT_EQ(reports, 0U);
    daemon->stop();
    ASSERT_TRUE(pump_until([&] { return reports > 0; }, 20s));
    EXPECT_FALSE(bus);
}

TEST_F(SessionBusTest, ALossWithoutPendingCallsOrBeforeAskingIsStillReported) {
    ASSERT_TRUE(connect());
    unsigned reports = 0;
    bus->on_lost([&] { ++reports; });
    daemon->stop();
    ASSERT_TRUE(pump_until([&] { return reports > 0; }, 20s));
    EXPECT_FALSE(pump_until([&] { return reports > 1; }, 100ms));
    bus->on_lost([&] { reports += 10; });
    EXPECT_EQ(reports, 1U);
    EXPECT_TRUE(pump_until([&] { return reports == 11; }, 20s));
}

TEST_F(SessionBusTest, ALossDuringACallFromTheOwnerIsReportedLater) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    const auto call = request("Hold", [](const BusReply &) { ADD_FAILURE() << "cancelled"; }, 60s);
    ASSERT_TRUE(call);
    unsigned losses = 0;
    bus->on_lost([&] {
        ++losses;
        bus.reset();
    });
    fail_bus_timer_updates = true;
    EXPECT_TRUE(bus->cancel(*call));
    fail_bus_timer_updates = false;
    EXPECT_NE(bus->last_error(), BusError::none);
    EXPECT_EQ(losses, 0U);
    ASSERT_TRUE(pump_until([&] { return losses == 1; }, 20s));
    EXPECT_FALSE(bus);
}

TEST_F(SessionBusTest, ShutdownSuppressesPendingCallsAndContainsThrowingCallbacks) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    unsigned callbacks = 0;
    ASSERT_TRUE(request("Ping", [&](const BusReply &) {
        ++callbacks;
        throw std::runtime_error("test callback failure");
    }));
    ASSERT_TRUE(pump_until([&] { return callbacks == 1; }));
    EXPECT_EQ(bus->callback_failures(), 1U);
    ASSERT_TRUE(request("Hold", [&](const BusReply &) { ++callbacks; }));
    ASSERT_TRUE(pump_until([&] { return held.size() == 1; }));
    ASSERT_TRUE(bus->finish());
    EXPECT_EQ(bus->pending(), 0U);
    EXPECT_EQ(bus->last_error(), BusError::stopped);
    expect_error(bus->call(nullptr, 1s, [](const BusReply &) {}), BusError::stopped);
    expect_error(bus->cancel(1), BusError::stopped);
    release_held();
    bool serviced = false;
    auto *idle = wl_event_loop_add_idle(
        loop, [](void *data) { *static_cast<bool *>(data) = true; }, &serviced);
    ASSERT_NE(idle, nullptr);
    ASSERT_TRUE(pump_until([&] { return serviced; }));
    EXPECT_EQ(callbacks, 1U);
    EXPECT_TRUE(bus->finish());
}

TEST_F(SessionBusTest, CallbackMayDestroyItsOwnerAndSuppressOtherReadyReplies) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(start_service());
    unsigned callbacks = 0;
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        ++callbacks;
        bus.reset();
    }));
    ASSERT_TRUE(request("Ping", [&](const BusReply &) { ++callbacks; }));
    ASSERT_TRUE(pump_until([&] { return !bus; }));
    EXPECT_EQ(callbacks, 1U);
    EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
}

TEST_F(SessionBusTest, RejectsCrossThreadOperationsAndInvalidMessages) {
    ASSERT_TRUE(connect());
    expect_error(bus->call(nullptr, 1s, [](const BusReply &) {}), BusError::invalid_arguments);
    sd_bus_message *message = nullptr;
    ASSERT_GE(sd_bus_message_new_method_call(bus->native_handle(), &message, "org.freedesktop.DBus",
                                             "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                             "ListNames"),
              0);
    expect_error(bus->call(message, 0us, [](const BusReply &) {}), BusError::invalid_arguments);
    expect_error(bus->call(message, -1us, [](const BusReply &) {}), BusError::invalid_arguments);
    expect_error(bus->call(message, 1s, {}), BusError::invalid_arguments);
    sd_bus_message_unref(message);
    EXPECT_EQ(bus->pending(), 0U);
    BusError finish_error = BusError::none;
    BusError cancel_error = BusError::none;
    BusError call_error = BusError::none;
    std::jthread foreign([&] {
        const auto finished = bus->finish();
        const auto cancelled = bus->cancel(1);
        const auto called = bus->call(nullptr, 1s, [](const BusReply &) {});
        finish_error = finished ? BusError::none : finished.error();
        cancel_error = cancelled ? BusError::none : cancelled.error();
        call_error = called ? BusError::none : called.error();
        EXPECT_EQ(bus->native_handle(), nullptr);
    });
    foreign.join();
    EXPECT_EQ(finish_error, BusError::wrong_thread);
    EXPECT_EQ(cancel_error, BusError::wrong_thread);
    EXPECT_EQ(call_error, BusError::wrong_thread);
}

TEST_F(SessionBusTest, FloodedRepliesYieldToOtherReadyWaylandSources) {
    ASSERT_TRUE(connect({.dispatch_budget = 1}));
    ASSERT_TRUE(start_service());
    const int sentinel = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(sentinel, 0);
    struct Observation {
        unsigned calls = 0;
        unsigned observed_calls = 0;
        bool observed = false;
    } observation;
    auto *source = wl_event_loop_add_fd(
        loop, sentinel, WL_EVENT_READABLE,
        [](int fd, std::uint32_t, void *data) -> int {
            std::uint64_t counter = 0;
            if (read(fd, &counter, sizeof(counter)) != sizeof(counter)) {
                return 0;
            }
            auto &record = *static_cast<Observation *>(data);
            record.observed_calls = record.calls;
            record.observed = true;
            return 0;
        },
        &observation);
    ASSERT_NE(source, nullptr);
    for (unsigned i = 0; i < 8; ++i) {
        ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::none);
            ++observation.calls;
            if (observation.calls == 1) {
                const std::uint64_t counter = 1;
                EXPECT_EQ(write(sentinel, &counter, sizeof(counter)), sizeof(counter));
            }
        }));
    }
    EXPECT_TRUE(pump_until([&] { return observation.calls == 8 && observation.observed; }));
    EXPECT_LT(observation.observed_calls, 8U);
    wl_event_source_remove(source);
    close(sentinel);
}

TEST_F(SessionBusTest, PermanentWakeFailureDrainsAllFailuresThroughBoundedTimerTurns) {
    ASSERT_TRUE(connect({.dispatch_budget = 1}));
    ASSERT_TRUE(start_service());
    std::array<unsigned, 4> completions{};
    struct Progress {
        const std::array<unsigned, 4> *completions;
        unsigned observed_completions = 0;
        bool dispatched = false;
    } progress{&completions};
    std::unique_ptr<wl_event_source, decltype(&wl_event_source_remove)> heartbeat(
        wl_event_loop_add_timer(
            loop,
            [](void *data) -> int {
                auto &record = *static_cast<Progress *>(data);
                for (const auto count : *record.completions) {
                    record.observed_completions += count;
                }
                record.dispatched = true;
                return 0;
            },
            &progress),
        wl_event_source_remove);
    ASSERT_NE(heartbeat, nullptr);
    for (std::size_t i = 0; i < completions.size(); ++i) {
        ASSERT_TRUE(request("Hold", [&, i](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::system);
            EXPECT_EQ(reply.native_error, -EIO);
            ++completions[i];
            if (i == 0) {
                EXPECT_EQ(wl_event_source_timer_update(heartbeat.get(), 1), 0);
            }
        }));
    }
    ASSERT_TRUE(pump_until([&] { return held.size() == completions.size(); }));
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        fail_bus_wakes = true;
    }));
    const bool completed = pump_until(
        [&] {
            return progress.dispatched && std::all_of(completions.begin(), completions.end(),
                                                      [](auto count) { return count == 1; });
        },
        200ms);
    EXPECT_TRUE(completed);
    EXPECT_TRUE(progress.dispatched);
    EXPECT_LT(progress.observed_completions, completions.size());
    EXPECT_EQ(bus->pending(), 0U);
    EXPECT_EQ(bus->last_error(), BusError::system);
    for (unsigned i = 0; i < 5; ++i) {
        EXPECT_EQ(wl_event_loop_dispatch(loop, 1), 0);
    }
    for (const auto count : completions) {
        EXPECT_EQ(count, 1U);
    }
}

TEST_F(SessionBusTest, FatalSchedulerFailureRejectsNewAdmissionAndAllowsCancelAndOwnerDestruction) {
    ASSERT_TRUE(connect({.dispatch_budget = 1}));
    ASSERT_TRUE(start_service());
    std::array<unsigned, 3> completions{};
    std::array<SessionBus::CallId, 3> ids{};
    for (std::size_t i = 0; i < completions.size(); ++i) {
        auto admitted = request("Hold", [&, i](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::system);
            ++completions[i];
            if (i == 0) {
                EXPECT_TRUE(bus->cancel(ids[1]));
            } else if (i == 2) {
                bus.reset();
            }
        });
        ASSERT_TRUE(admitted);
        ids[i] = *admitted;
    }
    ASSERT_TRUE(pump_until([&] { return held.size() == completions.size(); }));
    fail_bus_wakes = true;
    fail_bus_timer_updates = true;
    unsigned rejected_callbacks = 0;
    const auto rejected = request("Ping", [&](const BusReply &) { ++rejected_callbacks; });
    fail_bus_wakes = false;
    fail_bus_timer_updates = false;
    expect_error(rejected, BusError::system);
    EXPECT_EQ(rejected_callbacks, 0U);
    EXPECT_EQ(completions[0], 1U);
    EXPECT_EQ(completions[1], 0U);
    EXPECT_EQ(completions[2], 1U);
    EXPECT_FALSE(bus);
    EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
}

TEST_F(SessionBusTest, FatalSchedulerFailureAfterAReplyUnwindsBeforeOwnerDestruction) {
    ASSERT_TRUE(connect({.dispatch_budget = 1}));
    ASSERT_TRUE(start_service());
    std::array<unsigned, 3> completions{};
    std::array<SessionBus::CallId, 3> ids{};
    for (std::size_t i = 0; i < completions.size(); ++i) {
        auto admitted = request("Hold", [&, i](const BusReply &reply) {
            EXPECT_EQ(reply.error, BusError::system);
            ++completions[i];
            if (i == 0) {
                EXPECT_TRUE(bus->cancel(ids[1]));
            } else if (i == 2) {
                bus.reset();
            }
        });
        ASSERT_TRUE(admitted);
        ids[i] = *admitted;
    }
    ASSERT_TRUE(pump_until([&] { return held.size() == completions.size(); }));
    unsigned pings = 0;
    ASSERT_TRUE(request("Ping", [&](const BusReply &reply) {
        EXPECT_EQ(reply.error, BusError::none);
        ++pings;
        fail_bus_wakes = true;
        fail_bus_timer_updates = true;
    }));
    const bool destroyed = pump_until([&] { return !bus; }, 200ms);
    fail_bus_wakes = false;
    fail_bus_timer_updates = false;
    EXPECT_TRUE(destroyed);
    EXPECT_EQ(pings, 1U);
    EXPECT_EQ(completions[0], 1U);
    EXPECT_EQ(completions[1], 0U);
    EXPECT_EQ(completions[2], 1U);
    EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
}

} // namespace

extern "C" {
ssize_t __real_write(int, const void *, size_t);
ssize_t __wrap_write(int fd, const void *data, size_t size) {
    if (fail_bus_wakes && size == sizeof(std::uint64_t)) {
        std::array<char, 64> path{};
        std::array<char, 128> target{};
        std::snprintf(path.data(), path.size(), "/proc/self/fd/%d", fd);
        const auto count = readlink(path.data(), target.data(), target.size() - 1);
        if (count > 0 && std::strcmp(target.data(), "anon_inode:[eventfd]") == 0) {
            errno = EIO;
            return -1;
        }
    }
    return __real_write(fd, data, size);
}
int __real_wl_event_source_timer_update(wl_event_source *, int);
int __wrap_wl_event_source_timer_update(wl_event_source *source, int delay) {
    if (fail_bus_timer_updates) {
        errno = EIO;
        return -1;
    }
    return __real_wl_event_source_timer_update(source, delay);
}
}
