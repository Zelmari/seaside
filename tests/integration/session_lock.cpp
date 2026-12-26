// Locks the headless desktop with real lock screens and tries to see it, or to
// reach it, from everywhere else. Every pixel of every frame is checked.

#define SEASIDE_BLUR_NO_MAIN
#include "backdrop_blur.cpp" // NOLINT(bugprone-suspicious-include)

#include "bindings.hpp"
#include "ext-session-lock-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"
#include "part8_frame_fault.hpp"
#include "session_lock.hpp"
#include "text-input-unstable-v3-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wayland_listener.hpp"

#include <drm_fourcc.h>
#include <list>
#include <sys/resource.h>

extern "C" {
#include <wlr/config.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
struct wlr_scene_output;
struct wlr_scene_output_state_options;
bool __wrap_wlr_scene_output_build_state(wlr_scene_output *output, wlr_output_state *state,
                                         const wlr_scene_output_state_options *options);
bool __real_wlr_scene_output_build_state(wlr_scene_output *output, wlr_output_state *state,
                                         const wlr_scene_output_state_options *options);
}

bool finish_drawing(wlr_renderer *renderer) asm(
    "__wrap__Z24seaside_blur_finish_glesP12wlr_renderer");
bool processor_drawing(wlr_renderer *renderer) asm(
    "__wrap__Z26seaside_blur_uses_cpu_glesP12wlr_renderer");

namespace {

constexpr std::uint32_t lock_color = 0x224466;
constexpr std::uint32_t other_lock_color = 0x446688;
// Half transparent, and what is left of it above black.
constexpr std::uint32_t glass = 0x80604020, glass_color = 0x604020;
constexpr std::uint32_t wallpaper_color = 0xc0c0c0;
constexpr std::uint32_t icon_color = 0xffff00;
constexpr std::string_view any_window = "org.example.Window";

// The plain colour of a lock without a lock screen. Renderers round it.
bool abandoned_color(std::uint32_t rgb) {
    const auto near = [](std::uint32_t value, int expected) {
        return std::abs(static_cast<int>(value & 0xff) - expected) <= 1;
    };
    return near(rgb >> 16, 64) && near(rgb >> 8, 13) && near(rgb, 13);
}

// Buffers whose drawing the compositor has waited for. Drawing into one again
// takes it out.
std::set<const wlr_buffer *> finished;
const wlr_buffer *last_drawn = nullptr;
// Pretends that the processor runs OpenGL. Then every frame must wait.
bool processor_draws = false;

} // namespace

bool finish_drawing(wlr_renderer *) {
    // These tests draw without OpenGL, which is done at once.
    finished.insert(last_drawn);
    return true;
}

bool processor_drawing(wlr_renderer *) {
    return processor_draws;
}

bool __wrap_wlr_scene_output_build_state(wlr_scene_output *output, wlr_output_state *state,
                                         const wlr_scene_output_state_options *options) {
    const bool built = __real_wlr_scene_output_build_state(output, state, options);
    if (state->committed & WLR_OUTPUT_STATE_BUFFER) {
        last_drawn = state->buffer;
        finished.erase(last_drawn);
    }
    return built;
}

namespace {

// Looks at every pixel that is sent to one monitor.
struct Watch {
    explicit Watch(wlr_output *handle) : output(handle) {
        commit.connect(output->events.commit, *this, [](wl_listener *listener, void *data) {
            Watch::from(listener).committed(*static_cast<const wlr_output_event_commit *>(data));
        });
        present.connect(output->events.present, *this, [](wl_listener *listener, void *data) {
            auto &watch = Watch::from(listener);
            const auto &event = *static_cast<const wlr_output_event_present *>(data);
            if (event.presented && watch.frames && event.commit_seq >= watch.first) {
                ++watch.shown;
            }
        });
        destroy.connect(output->events.destroy, *this,
                        [](wl_listener *listener, void *) { Watch::from(listener).stop(); });
    }
    ~Watch() { stop(); }
    Watch(const Watch &) = delete;
    Watch &operator=(const Watch &) = delete;

    static Watch &from(wl_listener *listener) { return seaside::Listener<Watch>::from(listener); }
    void stop() {
        if (std::exchange(output, nullptr)) {
            for (auto *listener : {&commit, &present, &destroy}) {
                wl_list_remove(&listener->listener.link);
            }
        }
    }
    void arm(bool value) {
        armed = value;
        frames = shown = 0;
    }
    void committed(const wlr_output_event_commit &event) {
        if (!(event.state->committed & WLR_OUTPUT_STATE_BUFFER) || !event.state->buffer) {
            return;
        }
        auto *buffer = event.state->buffer;
        const auto width = static_cast<std::size_t>(buffer->width);
        std::vector<std::uint32_t> pixels(width * static_cast<std::size_t>(buffer->height));
        auto *client = wlr_client_buffer_get(buffer);
        auto *texture =
            client ? client->texture : wlr_texture_from_buffer(output->renderer, buffer);
        const wlr_texture_read_pixels_options options{
            .data = pixels.data(),
            .format = DRM_FORMAT_XRGB8888,
            .stride = static_cast<std::uint32_t>(width * sizeof(std::uint32_t)),
            .dst_x = 0,
            .dst_y = 0,
            .src_box = {}};
        const bool readable = texture && wlr_texture_read_pixels(texture, &options);
        if (!client) {
            wlr_texture_destroy(texture);
        }
        last.clear();
        for (const auto pixel : pixels) {
            last.insert(pixel & 0xffffff);
        }
#if WLR_HAS_GLES2_RENDERER
        // A finished picture may be shown again. wlroots clears the buffers of
        // a monitor that is being switched on by itself.
        if (!finished.contains(buffer) && !(event.state->committed & WLR_OUTPUT_STATE_ENABLED) &&
            (armed || (processor_draws && !client))) {
            ++leaks;
            print("Frame shown before it was drawn");
        }
#endif
        if (!armed) {
            return;
        }
        if (!frames++) {
            first = output->commit_seq;
        }
        const bool clean = readable && std::ranges::all_of(last, [](std::uint32_t rgb) {
                               return rgb == 0 || rgb == lock_color || rgb == other_lock_color ||
                                      rgb == glass_color || abandoned_color(rgb);
                           });
        if (!clean) {
            ++leaks;
            print("Frame shown while locked");
        }
    }
    void print(const char *text) const {
        std::fprintf(stderr, "%s: %s:", text, output ? output->name : "gone");
        for (const auto rgb : last) {
            std::fprintf(stderr, " %06x", rgb);
        }
        std::fputs("\n", stderr);
    }
    bool only(std::uint32_t rgb) const { return last.size() == 1 && *last.begin() == rgb; }
    bool abandoned() const { return last.size() == 1 && abandoned_color(*last.begin()); }

    wlr_output *output;
    std::set<std::uint32_t> last;
    std::uint32_t first = 0;
    unsigned frames = 0, shown = 0, leaks = 0;
    bool armed = false;
    seaside::Listener<Watch> commit, present, destroy;
};

struct LockSeat : LayerSeat {
    using LayerSeat::LayerSeat;

    bool locked_shortcut_pressed(std::uint32_t keysym) noexcept override {
        const bool console =
            keysym >= XKB_KEY_XF86Switch_VT_1 && keysym <= XKB_KEY_XF86Switch_VT_12;
        consoles += console;
        return console;
    }
    bool shortcut_pressed(std::uint8_t mods, std::uint32_t keysym) noexcept override {
        const bool used = LayerSeat::shortcut_pressed(mods, keysym);
        desktop_shortcuts += used;
        return used;
    }
    void cursor_surface(wlr_surface *surface, std::int32_t, std::int32_t) noexcept override {
        cursor = surface;
    }
    void cursor_shape(const char *) noexcept override { cursor = nullptr; }
    void drag_icon(wlr_drag_icon *icon) noexcept override { fixture.scene.set_drag_icon(icon); }

    unsigned consoles = 0, desktop_shortcuts = 0;
    wlr_surface *cursor = nullptr;
};

// A lock screen that sees input through its own seat, so it can tell exactly
// which keys and buttons reach it.
struct LockScreen {
    struct Screen {
        Subsurface view;
        ext_session_lock_surface_v1 *role = nullptr;
        std::uint32_t serial = 0, acked = 0;
        int width = 0, height = 0;
    };

    LockScreen() = default;
    ~LockScreen() {
        for (auto &screen : screens) {
            if (screen.role) {
                ext_session_lock_surface_v1_destroy(screen.role);
            }
        }
        if (keyboard) {
            wl_keyboard_destroy(keyboard);
        }
        if (lock) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy *>(lock));
        }
        if (manager) {
            ext_session_lock_manager_v1_destroy(manager);
        }
        for (const auto &[name, output] : outputs) {
            wl_output_destroy(output);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
    }
    LockScreen(const LockScreen &) = delete;
    LockScreen &operator=(const LockScreen &) = delete;

    bool connect(Connection &connection) { return connection.connect(client) && bind(connection); }

    bool bind(Connection &connection) {
        static const wl_registry_listener listener{
            .global =
                [](void *data, wl_registry *registry, std::uint32_t name, const char *interface,
                   std::uint32_t) {
                    auto &self = *static_cast<LockScreen *>(data);
                    if (std::strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0) {
                        self.manager = static_cast<ext_session_lock_manager_v1 *>(wl_registry_bind(
                            registry, name, &ext_session_lock_manager_v1_interface, 1));
                    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
                        self.outputs.emplace_back(
                            name, static_cast<wl_output *>(
                                      wl_registry_bind(registry, name, &wl_output_interface, 1)));
                    }
                },
            .global_remove = [](void *, wl_registry *, std::uint32_t) {}};
        registry = wl_display_get_registry(client.display);
        wl_registry_add_listener(registry, &listener, this);
        REQUIRE(connection.roundtrip(client) && manager);
        if (client.seat) {
            static const wl_keyboard_listener keys{
                .keymap = keyboard_keymap,
                .enter =
                    [](void *data, wl_keyboard *, std::uint32_t, wl_surface *, wl_array *held) {
                        static_cast<LockScreen *>(data)->held_on_enter +=
                            held->size / sizeof(std::uint32_t);
                    },
                .leave = [](void *, wl_keyboard *, std::uint32_t, wl_surface *) {},
                .key =
                    [](void *data, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t key,
                       std::uint32_t state) {
                        auto &self = *static_cast<LockScreen *>(data);
                        (state == WL_KEYBOARD_KEY_STATE_PRESSED ? self.pressed : self.released)
                            .push_back(key);
                    },
                .modifiers = [](void *, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t,
                                std::uint32_t, std::uint32_t) {},
                .repeat_info = keyboard_repeat};
            keyboard = wl_seat_get_keyboard(client.seat);
            wl_keyboard_add_listener(keyboard, &keys, this);
        }
        return true;
    }

    void request() {
        static const ext_session_lock_v1_listener listener{
            .locked = [](void *data,
                         ext_session_lock_v1 *) { ++static_cast<LockScreen *>(data)->locked; },
            .finished = [](void *data,
                           ext_session_lock_v1 *) { ++static_cast<LockScreen *>(data)->finished; }};
        lock = ext_session_lock_manager_v1_lock(manager);
        ext_session_lock_v1_add_listener(lock, &listener, this);
    }

    bool add_surface(Connection &connection, wl_output *output) {
        static const ext_session_lock_surface_v1_listener listener{
            .configure = [](void *data, ext_session_lock_surface_v1 *, std::uint32_t serial,
                            std::uint32_t width, std::uint32_t height) {
                auto &screen = *static_cast<Screen *>(data);
                screen.serial = serial;
                screen.width = static_cast<int>(width);
                screen.height = static_cast<int>(height);
            }};
        auto &screen = screens.emplace_back();
        screen.view.surface = wl_compositor_create_surface(client.compositor);
        screen.role = ext_session_lock_v1_get_lock_surface(lock, screen.view.surface, output);
        ext_session_lock_surface_v1_add_listener(screen.role, &listener, &screen);
        return connection.roundtrip(client);
    }

    static void accept_size(Screen &screen) {
        if (screen.acked != screen.serial) {
            screen.acked = screen.serial;
            ext_session_lock_surface_v1_ack_configure(screen.role, screen.serial);
        }
    }

    bool paint(Connection &connection, Screen &screen, std::uint32_t rgb = lock_color) {
        REQUIRE(screen.serial);
        accept_size(screen);
        return connection.attach_subsurface(client, screen.view, screen.width, screen.height, rgb);
    }

    bool cover(Connection &connection, std::uint32_t rgb = lock_color) {
        for (const auto &[name, output] : outputs) {
            REQUIRE(add_surface(connection, output) && paint(connection, screens.back(), rgb));
        }
        return true;
    }

    void unlock() {
        ext_session_lock_v1_unlock_and_destroy(std::exchange(lock, nullptr));
        wl_display_flush(client.display);
    }
    // Ends the connection the way SIGKILL does, without any goodbye.
    void kill() const { shutdown(wl_display_get_fd(client.display), SHUT_RDWR); }

    bool has_keyboard() const {
        return std::ranges::any_of(screens, [&](const Screen &screen) {
            return client.keyboard_surface && client.keyboard_surface == screen.view.surface;
        });
    }

    Client client;
    wl_registry *registry = nullptr;
    wl_keyboard *keyboard = nullptr;
    ext_session_lock_manager_v1 *manager = nullptr;
    ext_session_lock_v1 *lock = nullptr;
    std::vector<std::pair<std::uint32_t, wl_output *>> outputs;
    std::list<Screen> screens;
    std::vector<std::uint32_t> pressed, released;
    std::size_t held_on_enter = 0;
    unsigned locked = 0, finished = 0;
};

// A desktop with a wallpaper and two monitors, wired up like the session.
struct LockTest {
    explicit LockTest(const Fixture &fixture)
        : fixture(fixture), desktop(fixture.desktop), left(fixture.output()),
          right(fixture.output()), seat(fixture), published(fixture), connection(fixture.display) {}
    ~LockTest() {
        for (const auto &watch : watches) {
            watch->print("Last frame");
        }
        lock.reset();
        for (auto &output : {left.get(), right.get()}) {
            if (output && part3_output_handle(output)) {
                desktop.remove_output(part3_output_handle(output));
            }
        }
    }

    bool start() {
        REQUIRE(left && right && published.windows && published.workspaces && seat.start(true));
        auto wallpaper = std::make_shared<seaside::PixelImage>();
        wallpaper->width = wallpaper->height = 1;
        wallpaper->pixels = {0xc0, 0xc0, 0xc0, 0xff};
        auto image = seaside::Scene::prepare_wallpaper(std::move(wallpaper));
        REQUIRE(image);
        fixture.scene.set_wallpaper(std::move(*image));
        auto created = seaside::OutputCapture::create(fixture.display);
        REQUIRE(created);
        capture.emplace(std::move(*created));
        REQUIRE(fixture.scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                    capture->copy_manager()));
        lock = seaside::SessionLock::create(
            fixture.display, fixture.scene, *seat.input, desktop,
            {.available = [this] { return available; },
             .others_dark = [this] { return others_dark; },
             .blank = [this](wlr_output *output) { return blank(output); },
             .pointer = [this] { return std::pair{seat.x, seat.y}; },
             .changed = [this](bool value) { changed(value); },
             .status_changed = [this] { status_changed(); }});
        REQUIRE(lock);
        REQUIRE(add(left.get(), "left", 0) && add(right.get(), "right", 160));
        return true;
    }

    bool add(part3_output *output, const char *name, int x) {
        auto *handle = part3_output_handle(output);
        watches.push_back(std::make_unique<Watch>(handle));
        watches.back()->arm(lock->active());
        REQUIRE(desktop.add_output(handle, name, {x, 0, 160, 90}));
        REQUIRE(capture->add_output(handle, x, 0));
        return true;
    }
    void remove(part3_output *output) {
        auto *handle = part3_output_handle(output);
        desktop.remove_output(handle);
        capture->remove_output(handle);
        for (const auto &watch : watches) {
            if (watch->output == handle) {
                watch->stop();
            }
        }
    }

    bool blank(const wlr_output *handle) {
        ++blank_attempts;
        auto *output = handle == part3_output_handle(left.get()) ? left.get() : right.get();
        if (!can_blank || !part3_output_set_enabled(output, false)) {
            return false;
        }
        for (const auto &watch : watches) {
            if (watch->output == handle) {
                // Off means that the old picture is gone.
                watch->shown = 1;
                watch->last.clear();
            }
        }
        (void)part3_output_set_enabled(output, true);
        return true;
    }

    void changed(bool value) {
        changes.push_back(value);
        published.accepting = !value;
        published.windows->set_paused(value);
        if (value) {
            capture->drop_pending();
        }
        for (const auto &watch : watches) {
            watch->arm(value);
        }
    }
    void status_changed() {
        statuses.push_back(lock->status());
        if (statuses.back().locked && !confirmed) {
            confirmed = true;
            // This is the moment the lock screen is told, seen from inside.
            for (const auto &watch : watches) {
                if (watch->output && watch->output->enabled && !watch->shown) {
                    std::fprintf(stderr, "Locked before %s showed it\n", watch->output->name);
                    ++early;
                }
            }
        }
    }

    // Maps a window that fills its monitor's middle with one colour.
    bool map(Client &client, WindowId &id, double x, std::uint32_t rgb, const char *title) {
        seat.x = x;
        seat.y = 45;
        part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
        seat.click(x, 88);
        REQUIRE(client.display || connection.connect(client));
        REQUIRE(connection.open(client));
        xdg_toplevel_set_title(client.toplevel, title);
        xdg_toplevel_set_app_id(client.toplevel, any_window.data());
        REQUIRE(connection.attach(client, 100, 60, true, rgb));
        id = desktop.keyboard_window().value_or(0);
        REQUIRE(id &&
                connection.wait(client, [&] { return client.keyboard_surface == client.surface; }));
        return true;
    }

    bool lock_with(LockScreen &screen, bool paint = true) {
        confirmed = false;
        REQUIRE(screen.client.display || screen.connect(connection));
        screen.request();
        REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
        REQUIRE(lock->active() && lock->status().locked && lock->status().lock_screen);
        if (paint) {
            REQUIRE(screen.cover(connection));
            REQUIRE(connection.wait(screen.client, [&] {
                return std::ranges::all_of(watches, [](const auto &watch) {
                    return !watch->output || !watch->output->enabled || watch->only(lock_color);
                });
            }));
            REQUIRE(connection.wait(screen.client, [&] { return screen.has_keyboard(); }));
        }
        return true;
    }

    // Covers both monitors and checks the sizes that the lock screen was given.
    bool add_surface_sizes(LockScreen &screen) {
        REQUIRE(screen.cover(connection));
        for (const auto &surface : screen.screens) {
            REQUIRE(surface.width == 160 && surface.height == 90);
        }
        return true;
    }

    bool shows(Client &client, std::size_t monitor, std::uint32_t rgb) {
        return connection.wait(client, [&] { return watches[monitor]->last.contains(rgb); });
    }
    // Lets frames, timers and clients run for a while.
    bool run(Client &client, int milliseconds) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        while (std::chrono::steady_clock::now() < end) {
            REQUIRE(connection.pump(client));
        }
        return true;
    }
    bool clean() const {
        REQUIRE(early == 0);
        for (const auto &watch : watches) {
            REQUIRE(watch->leaks == 0);
        }
        REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
        return true;
    }

    const Fixture &fixture;
    seaside::Desktop &desktop;
    Output left, right;
    LockSeat seat;
    PublishedLists published;
    Connection connection;
    std::optional<seaside::OutputCapture> capture;
    std::vector<std::unique_ptr<Watch>> watches;
    std::unique_ptr<seaside::SessionLock> lock;
    std::vector<bool> changes;
    std::vector<seaside::SessionLock::Status> statuses;
    unsigned early = 0;
    bool confirmed = false;
    bool available = true, others_dark = true, can_blank = true;
    unsigned blank_attempts = 0;
};

wl_output *other_output(const LockScreen &screen) {
    return screen.outputs.back().second;
}

// The lock hides everything at once, and says so only after both monitors have
// shown it. Unlocking brings the desktop and its keyboard back.
bool run_lock_and_unlock(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client first, second;
    WindowId first_id{}, second_id{};
    REQUIRE(test.map(first, first_id, 200, green, "right window"));
    REQUIRE(test.map(second, second_id, 40, red, "left window"));
    REQUIRE(test.shows(second, 0, red) && test.shows(second, 1, green));
    REQUIRE(test.shows(second, 0, wallpaper_color));

    // The lock screen draws nothing for now. Both monitors go black without it.
    LockScreen screen;
    REQUIRE(test.lock_with(screen, false));
    REQUIRE((test.changes == std::vector{true}) && test.early == 0);
    REQUIRE(
        (test.statuses == std::vector<seaside::SessionLock::Status>{{false, true}, {true, true}}));
    for (const auto &watch : test.watches) {
        REQUIRE(watch->frames && watch->shown && watch->only(0));
    }
    REQUIRE(connection.roundtrip(second) && !second.keyboard_surface && !second.pointer_surface);
    REQUIRE(!fixture.scene.visible_output(fixture.scene.window_surface(first_id)));

    // Its surfaces have the size of their monitors and take the keyboard.
    REQUIRE(test.add_surface_sizes(screen));
    REQUIRE(connection.wait(screen.client, [&] {
        return test.watches[0]->only(lock_color) && test.watches[1]->only(lock_color);
    }));
    REQUIRE(connection.wait(screen.client, [&] { return screen.has_keyboard(); }));

    // A locked session at rest draws nothing.
    REQUIRE(test.run(screen.client, 50));
    const auto idle = test.watches[0]->frames + test.watches[1]->frames;
    REQUIRE(test.run(screen.client, 300));
    REQUIRE(test.watches[0]->frames + test.watches[1]->frames == idle);

    // Hidden windows may go on drawing, open and close. Nothing of it shows.
    for (int i = 0; i < 5; ++i) {
        REQUIRE(connection.repaint_surface(first, 100, 60, i % 2 ? green : blue));
    }
    Client late;
    REQUIRE(connection.connect(late) && connection.open(late));
    REQUIRE(connection.attach(late, 60, 40, true, blue));
    REQUIRE(connection.roundtrip(late) && !late.keyboard_surface);
    REQUIRE(connection.roundtrip(screen.client) && screen.has_keyboard());
    REQUIRE(test.clean());

    screen.unlock();
    REQUIRE(connection.wait(second, [&] { return !test.lock->active(); }));
    REQUIRE((test.changes == std::vector{true, false}) &&
            test.lock->status() == seaside::SessionLock::Status{});
    REQUIRE(test.shows(second, 0, wallpaper_color) && test.shows(second, 1, blue));
    REQUIRE(test.desktop.keyboard_window());
    REQUIRE(connection.roundtrip(late) && connection.roundtrip(second) &&
            connection.roundtrip(screen.client));
    REQUIRE((late.keyboard_surface != nullptr) != (second.keyboard_surface != nullptr));
    REQUIRE(!screen.client.keyboard_surface);
    REQUIRE(test.clean());

    // The session can be locked again, by the same program or another one.
    LockScreen again;
    REQUIRE(test.lock_with(again));
    processor_draws = true;
    again.unlock();
    REQUIRE(connection.wait(second, [&] { return !test.lock->active(); }));
    REQUIRE(test.shows(second, 0, wallpaper_color));
    for (const auto color : {red, green, blue}) {
        REQUIRE(connection.repaint_surface(first, 100, 60, color));
        REQUIRE(test.shows(second, 1, color));
    }
    return test.clean();
}

// A monitor that still shows the desktop holds the answer back, however long it
// takes. A monitor that shows nothing at all does not.
bool run_lock_confirmation(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    {
        // A display that is no longer part of the desktop but could not be turned off.
        test.others_dark = false;
        LockScreen screen;
        REQUIRE(screen.connect(connection));
        screen.request();
        REQUIRE(test.run(screen.client, 400));
        REQUIRE(test.lock->active() && !test.lock->status().locked && !screen.locked);
        REQUIRE(test.watches[0]->shown && test.watches[1]->shown);
        test.others_dark = true;
        REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
        screen.unlock();
        REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
        REQUIRE(test.shows(window, 0, red));
    }
    // The first locked frame of one monitor fails, twice.
    for (int i = 0; i < 2; ++i) {
        auto *failing = part3_output_handle(i ? test.left.get() : test.right.get());
        part8_reject_next_frame(failing);
        LockScreen screen;
        REQUIRE(test.lock_with(screen));
        REQUIRE(test.clean());
        screen.unlock();
        REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
        REQUIRE(test.shows(window, 0, red));
    }
    // A monitor accepts frames but never shows them, and nothing else asks for one.
    {
        struct Unseen {
            wl_listener listener{};
            int left = 3;
        } unseen;
        static_assert(std::is_standard_layout_v<Unseen>);
        unseen.listener.notify = [](wl_listener *listener, void *data) {
            auto &self = *reinterpret_cast<Unseen *>(listener);
            if (self.left > 0) {
                --self.left;
                static_cast<wlr_output_event_present *>(data)->presented = false;
            }
        };
        LockScreen screen;
        REQUIRE(screen.connect(connection));
        // First in the list, so that the lock hears about it afterwards.
        wl_list_insert(&part3_output_handle(test.right.get())->events.present.listener_list,
                       &unseen.listener.link);
        screen.request();
        const bool locked = connection.wait(screen.client, [&] { return screen.locked == 1; });
        wl_list_remove(&unseen.listener.link);
        REQUIRE(locked && unseen.left == 0 && test.clean());
        screen.unlock();
        REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
        REQUIRE(test.shows(window, 0, red));
    }
    // One display sleeps, then both do. They wake up locked.
    for (const bool both : {false, true}) {
        REQUIRE(part3_output_set_enabled(test.right.get(), false));
        REQUIRE(!both || part3_output_set_enabled(test.left.get(), false));
        LockScreen screen;
        REQUIRE(test.lock_with(screen, false));
        REQUIRE(part3_output_set_enabled(test.right.get(), true));
        REQUIRE(!both || part3_output_set_enabled(test.left.get(), true));
        fixture.scene.schedule_frame(part3_output_handle(test.right.get()));
        REQUIRE(connection.wait(screen.client, [&] { return test.watches[1]->shown > 0; }));
        REQUIRE(screen.cover(connection));
        REQUIRE(connection.wait(screen.client, [&] {
            return test.watches[0]->only(lock_color) && test.watches[1]->only(lock_color);
        }));
        // Sleeping and waking while locked is safe too.
        REQUIRE(part3_output_set_enabled(test.right.get(), false));
        REQUIRE(connection.repaint_surface(window, 100, 60, red));
        REQUIRE(part3_output_set_enabled(test.right.get(), true));
        REQUIRE(test.run(screen.client, 60) && test.clean());
        screen.unlock();
        REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
        REQUIRE(test.shows(window, 0, red));
    }
    // A display falls asleep before it could show the lock.
    {
        part8_reject_next_frame(part3_output_handle(test.right.get()));
        LockScreen screen;
        REQUIRE(screen.connect(connection));
        screen.request();
        REQUIRE(connection.wait(screen.client, [&] { return test.lock->active(); }));
        REQUIRE(part3_output_set_enabled(test.right.get(), false));
        REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
        REQUIRE(part3_output_set_enabled(test.right.get(), true));
        REQUIRE(test.run(screen.client, 60) && test.clean());
        screen.unlock();
        REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    }
    // All monitors are gone, as on another virtual terminal.
    test.remove(test.left.get());
    test.remove(test.right.get());
    LockScreen screen;
    REQUIRE(test.lock_with(screen, false));
    REQUIRE(test.add(test.left.get(), "left", 0) && test.add(test.right.get(), "right", 160));
    fixture.scene.schedule_frame(part3_output_handle(test.left.get()));
    REQUIRE(connection.wait(screen.client, [&] { return test.watches.back()->frames > 0; }));
    REQUIRE(test.watches.back()->only(0));
    return test.clean();
}

// Monitors come and go while the session is locked.
bool run_lock_hotplug(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window, other;
    WindowId id{}, other_id{};
    REQUIRE(test.map(other, other_id, 200, green, "right"));
    REQUIRE(test.map(window, id, 40, red, "left") && test.shows(window, 0, red));
    LockScreen screen;
    REQUIRE(test.lock_with(screen));

    // Unplug the right monitor. Its window moves, unseen.
    test.remove(test.right.get());
    test.right.reset();
    REQUIRE(test.run(screen.client, 60) && screen.has_keyboard() && test.clean());

    // A new one starts black and gets the lock screen once that has drawn.
    auto fresh = fixture.output();
    REQUIRE(fresh && test.add(fresh.get(), "fresh", 160));
    REQUIRE(connection.wait(screen.client, [&] {
        return test.watches.back()->shown > 0 && screen.outputs.size() == 3;
    }));
    REQUIRE(test.watches.back()->only(0));
    REQUIRE(screen.add_surface(connection, other_output(screen)));
    REQUIRE(screen.screens.back().width == 160 && screen.screens.back().height == 90);
    REQUIRE(screen.paint(connection, screen.screens.back()));
    REQUIRE(connection.wait(screen.client, [&] { return test.watches.back()->only(lock_color); }));

    // A new mode, scale and rotation. The surface follows and leaves no gap that
    // shows the desktop.
    auto &last = screen.screens.back();
    auto serial = last.serial;
    REQUIRE(part3_output_set_scale(fresh.get(), 2));
    REQUIRE(test.desktop.update_output(part3_output_handle(fresh.get()), {160, 0, 80, 45}));
    REQUIRE(connection.wait(screen.client, [&] { return last.serial != serial; }));
    REQUIRE(last.width == 80 && last.height == 45 && screen.paint(connection, last));
    REQUIRE(connection.wait(screen.client, [&] { return test.watches.back()->only(lock_color); }));
    serial = last.serial;
    REQUIRE(part3_output_set_transform(fresh.get(), WL_OUTPUT_TRANSFORM_90));
    REQUIRE(test.desktop.update_output(part3_output_handle(fresh.get()), {160, 0, 45, 80}));
    REQUIRE(connection.wait(screen.client, [&] { return last.serial != serial; }));
    REQUIRE(last.width == 45 && last.height == 80 && test.run(screen.client, 40));

    // The monitor with the focused surface goes. Another surface takes over.
    test.seat.x = 200;
    test.remove(test.left.get());
    test.left.reset();
    REQUIRE(connection.wait(screen.client,
                            [&] { return screen.client.keyboard_surface == last.view.surface; }));
    REQUIRE(test.clean());
    screen.unlock();
    REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    REQUIRE(connection.wait(window, [&] { return test.desktop.keyboard_window().has_value(); }));
    REQUIRE(test.clean());
    test.remove(fresh.get());
    return true;
}

// Without its lock screen the session stays locked, and a new one takes over.
bool run_lock_crash(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    const auto abandoned = [&] {
        REQUIRE(connection.wait(window, [&] {
            return !test.lock->status().lock_screen && test.watches[0]->abandoned() &&
                   test.watches[1]->abandoned();
        }));
        REQUIRE(test.lock->active());
        REQUIRE(connection.roundtrip(window) && !window.keyboard_surface);
        test.seat.key(KEY_A);
        test.seat.click(60, 45);
        REQUIRE(connection.roundtrip(window) && window.keys == 0 && !window.pointer_surface);
        return test.clean();
    };
    {
        LockScreen crashed;
        REQUIRE(test.lock_with(crashed));
        crashed.kill();
        REQUIRE(abandoned() && test.lock->status().locked);
    }
    {
        // Killed before it was told that the session is locked.
        LockScreen crashed;
        test.others_dark = false;
        REQUIRE(crashed.connect(connection));
        crashed.request();
        REQUIRE(connection.wait(crashed.client, [&] { return test.lock->status().lock_screen; }));
        crashed.kill();
        REQUIRE(abandoned());
        test.others_dark = true;
    }
    {
        // A lock screen that takes over but unlocks before it may.
        LockScreen hasty;
        REQUIRE(hasty.connect(connection));
        hasty.request();
        hasty.unlock();
        REQUIRE(!connection.roundtrip(hasty.client));
        REQUIRE(wl_display_get_error(hasty.client.display) == EPROTO);
        REQUIRE(abandoned());
    }
    {
        // One that leaves without unlocking, which the protocol forbids.
        LockScreen rude;
        REQUIRE(test.lock_with(rude));
        ext_session_lock_v1_destroy(std::exchange(rude.lock, nullptr));
        REQUIRE(!connection.roundtrip(rude.client));
        REQUIRE(wl_display_get_error(rude.client.display) == EPROTO);
        REQUIRE(abandoned());
    }
    {
        // Its surfaces alone going away leaves black, not the desktop.
        LockScreen blank;
        REQUIRE(test.lock_with(blank));
        for (auto &screen : blank.screens) {
            ext_session_lock_surface_v1_destroy(std::exchange(screen.role, nullptr));
        }
        blank.screens.clear();
        REQUIRE(connection.wait(
            blank.client, [&] { return test.watches[0]->only(0) && test.watches[1]->only(0); }));
        REQUIRE(test.lock->status().lock_screen);
        blank.kill();
        REQUIRE(abandoned());
    }
    test.confirmed = false;
    LockScreen rescue;
    REQUIRE(test.lock_with(rescue));
    test.seat.key(KEY_A);
    REQUIRE(connection.wait(rescue.client, [&] { return rescue.released.size() == 1; }));
    rescue.unlock();
    REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    REQUIRE(test.shows(window, 0, red));
    REQUIRE(connection.wait(window, [&] { return window.keyboard_surface == window.surface; }));
    REQUIRE((test.changes == std::vector{true, false}));
    return test.clean();
}

// A lock belongs to one lock screen at a time.
bool run_second_lock(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));

    // While the session ends, there is nothing left to lock.
    test.available = false;
    LockScreen refused;
    REQUIRE(refused.connect(connection));
    refused.request();
    REQUIRE(connection.wait(refused.client, [&] { return refused.finished == 1; }));
    REQUIRE(!refused.locked && !test.lock->active() && test.changes.empty());
    REQUIRE(connection.roundtrip(window) && window.keyboard_surface == window.surface);
    test.available = true;

    LockScreen first, second;
    REQUIRE(test.lock_with(first));
    REQUIRE(second.connect(connection));
    second.request();
    REQUIRE(second.add_surface(connection, second.outputs.front().second));
    REQUIRE(connection.wait(second.client, [&] { return second.finished == 1; }));
    REQUIRE(!second.locked && !second.screens.front().serial);
    REQUIRE(first.finished == 0 && test.lock->status().lock_screen);
    test.seat.key(KEY_B);
    REQUIRE(connection.roundtrip(second.client) && second.pressed.empty());
    REQUIRE(connection.roundtrip(first.client) && first.pressed.size() == 1);
    // It can neither unlock nor end the lock by leaving.
    second.unlock();
    (void)connection.roundtrip(second.client);
    REQUIRE(test.lock->active() && test.lock->status().lock_screen);
    second.kill();
    REQUIRE(test.run(first.client, 40) && test.lock->active() && test.watches[0]->only(lock_color));
    first.unlock();
    REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    return test.clean();
}

constexpr auto vt_modifiers = std::array{KEY_LEFTCTRL, KEY_LEFTALT};

// Keys and buttons that are down when the lock begins or ends belong to nobody.
bool run_lock_held_input(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &seat = test.seat;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    const auto geometry = test.desktop.windows().view(id).geometry;
    seat.x = geometry.x + 20;
    seat.y = geometry.y + 20;
    part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
    REQUIRE(connection.wait(window, [&] { return window.pointer_surface == window.surface; }));
    window.button_serial = 0;
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    seat.key_state(KEY_A, true);
    seat.key_state(KEY_LEFTMETA, true);
    REQUIRE(connection.wait(window, [&] { return window.keys && window.button_serial; }));

    LockScreen screen;
    REQUIRE(test.lock_with(screen));
    REQUIRE(connection.roundtrip(window) && !window.keyboard_surface && !window.pointer_surface);
    const auto keys = window.keys, releases = window.key_releases;
    const auto buttons = window.button_releases;
    seat.key_state(KEY_A, false);
    seat.key_state(KEY_LEFTMETA, false);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.roundtrip(screen.client) && connection.roundtrip(window));
    REQUIRE(screen.held_on_enter == 0 && screen.pressed.empty() && screen.released.empty());
    REQUIRE(screen.client.button_releases == 0 && !screen.client.button_serial);
    REQUIRE(screen.client.depressed_modifiers == 0);
    REQUIRE(window.keys == keys && window.key_releases == releases &&
            window.button_releases == buttons);

    // Afterwards the lock screen gets everything, and the desktop nothing.
    seat.key(KEY_A);
    seat.click(60, 45);
    seat.key(KEY_F8);
    seat.key_state(KEY_LEFTMETA, true);
    seat.key(KEY_Q);
    seat.key(KEY_2);
    seat.key_state(KEY_LEFTMETA, false);
    REQUIRE(connection.wait(screen.client, [&] { return screen.released.size() == 5; }));
    REQUIRE(
        (screen.pressed == std::vector<std::uint32_t>{KEY_A, KEY_F8, KEY_LEFTMETA, KEY_Q, KEY_2}));
    REQUIRE(screen.client.button_releases == 1 && screen.client.button_serial);
    REQUIRE(seat.desktop_shortcuts == 0 && seat.shortcuts == 0);
    REQUIRE(connection.roundtrip(window) && window.keys == keys && !window.close_requested &&
            !window.configured.fullscreen && window.button_releases == buttons);

    // Switching consoles is the one shortcut that works.
    for (const auto key : vt_modifiers) {
        seat.key_state(key, true);
    }
    seat.key(KEY_F3);
    for (const auto key : vt_modifiers) {
        seat.key_state(key, false);
    }
    REQUIRE(seat.consoles == 1 && seat.desktop_shortcuts == 0);
    REQUIRE(connection.roundtrip(screen.client));
    REQUIRE(!std::ranges::contains(screen.pressed, std::uint32_t{KEY_F3}));

    // The Enter that ends the password is still down when the desktop returns.
    seat.key_state(KEY_ENTER, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.wait(screen.client, [&] {
        return std::ranges::contains(screen.pressed, std::uint32_t{KEY_ENTER});
    }));
    // A second keyboard of the client's own shows which keys come with the focus.
    LockScreen sibling;
    REQUIRE(connection.connect_sibling(sibling.client, window));
    REQUIRE(sibling.bind(connection));
    screen.unlock();
    REQUIRE(connection.wait(window, [&] { return window.keyboard_surface == window.surface; }));
    REQUIRE(connection.roundtrip(window) && sibling.held_on_enter == 0);
    seat.key_state(KEY_ENTER, false);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.roundtrip(window) && window.keys == keys &&
            window.key_releases == releases && window.button_releases == buttons);
    seat.key(KEY_ENTER);
    REQUIRE(connection.wait(window, [&] { return window.keys == keys + 1; }));
    seat.key_state(KEY_LEFTMETA, true);
    seat.key(KEY_2);
    seat.key_state(KEY_LEFTMETA, false);
    REQUIRE(seat.desktop_shortcuts == 1);
    return test.clean();
}

// Drags, menus, pointer locks and cursors of hidden apps end with the desktop.
bool run_lock_grabs(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &seat = test.seat;
    auto *server_seat = seat.input->seat();
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    const auto geometry = test.desktop.windows().view(id).geometry;
    const auto press_window = [&] {
        seat.x = geometry.x + 20;
        seat.y = geometry.y + 20;
        part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
        window.button_serial = 0;
        part3_input_button(seat.devices.get(), BTN_LEFT, true);
        return connection.wait(window, [&] { return window.button_serial != 0; });
    };
    const auto release = [&] { part3_input_button(seat.devices.get(), BTN_LEFT, false); };
    const auto unlock = [&](LockScreen &screen) {
        screen.unlock();
        return connection.wait(window, [&] {
            return !test.lock->active() && window.keyboard_surface == window.surface;
        });
    };

    // The user moves a window.
    seat.key_state(KEY_LEFTMETA, true);
    seat.x = geometry.x + 20;
    seat.y = geometry.y + 20;
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    part3_input_relative(seat.devices.get(), 4, 3, 4, 3);
    const auto moving = test.desktop.windows().view(id).geometry;
    REQUIRE(moving.x != geometry.x);
    {
        LockScreen screen;
        REQUIRE(test.lock_with(screen));
        const auto before = test.desktop.windows().view(id).geometry;
        part3_input_relative(seat.devices.get(), 9, 9, 9, 9);
        release();
        seat.key_state(KEY_LEFTMETA, false);
        REQUIRE(connection.roundtrip(screen.client));
        REQUIRE(test.desktop.windows().view(id).geometry == before);
        REQUIRE(screen.client.button_releases == 0);
        REQUIRE(unlock(screen));
        part3_input_relative(seat.devices.get(), -9, -9, -9, -9);
        REQUIRE(test.desktop.windows().view(id).geometry == before);
    }

    // An app drags something, with a picture at the pointer.
    REQUIRE(window.data_devices);
    const std::unique_ptr<wl_data_device, decltype(&wl_data_device_release)> data_device{
        wl_data_device_manager_get_data_device(window.data_devices, window.seat),
        wl_data_device_release};
    Subsurface icon;
    icon.surface = wl_compositor_create_surface(window.compositor);
    REQUIRE(press_window());
    wl_data_device_start_drag(data_device.get(), nullptr, window.surface, icon.surface,
                              window.button_serial);
    REQUIRE(connection.attach_subsurface(window, icon, 20, 20, icon_color));
    part3_input_relative(seat.devices.get(), 2, 2, 2, 2);
    REQUIRE(part3_seat_has_drag(server_seat) && test.shows(window, 0, icon_color));
    {
        LockScreen screen;
        REQUIRE(test.lock_with(screen));
        REQUIRE(!part3_seat_has_drag(server_seat));
        release();
        // A press on the lock screen can't be turned into a drag either.
        seat.x = 60;
        part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
        part3_input_button(seat.devices.get(), BTN_LEFT, true);
        REQUIRE(connection.wait(screen.client, [&] { return screen.client.button_serial; }));
        const std::unique_ptr<wl_data_device, decltype(&wl_data_device_release)> locked_device{
            wl_data_device_manager_get_data_device(screen.client.data_devices, screen.client.seat),
            wl_data_device_release};
        wl_data_device_start_drag(locked_device.get(), nullptr, screen.screens.front().view.surface,
                                  nullptr, screen.client.button_serial);
        REQUIRE(connection.roundtrip(screen.client) && !part3_seat_has_drag(server_seat));
        release();
        REQUIRE(unlock(screen));
        REQUIRE(test.shows(window, 0, wallpaper_color) &&
                !test.watches[0]->last.contains(icon_color));
    }

    // An app has a menu open, which holds the keyboard and the pointer. Then a bar has.
    Layer bar;
    bar.create(window, window.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP,
               ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, 40, 10, 0);
    REQUIRE(map_layer(connection, window, bar, 40, 10, blue));
    for (Layer *owner : {static_cast<Layer *>(nullptr), &bar}) {
        REQUIRE(press_window());
        Popup menu;
        REQUIRE(connection.open_popup(window, menu, owner, window.button_serial, 0, nullptr, blue));
        REQUIRE(wlr_seat_pointer_has_grab(server_seat));
        release();
        LockScreen screen;
        REQUIRE(test.lock_with(screen));
        REQUIRE(connection.wait(window, [&] { return menu.dismissed; }));
        REQUIRE(!wlr_seat_pointer_has_grab(server_seat) &&
                !wlr_seat_keyboard_has_grab(server_seat));
        // The app tries again from behind the lock.
        Popup hidden;
        (void)connection.open_popup(window, hidden, owner, window.button_serial, 0, nullptr, blue);
        REQUIRE(connection.roundtrip(window) && window.keyboard_surface != hidden.surface);
        REQUIRE(!wlr_seat_pointer_has_grab(server_seat) &&
                !wlr_seat_keyboard_has_grab(server_seat));
        seat.key(KEY_A);
        REQUIRE(connection.wait(screen.client, [&] { return screen.released.size() == 1; }));
        REQUIRE(unlock(screen));
    }
    bar.destroy();

    // A game holds the pointer and hides the cursor.
    REQUIRE(press_window());
    release();
    struct Held {
        unsigned locked = 0, unlocked = 0;
    } held;
    static const zwp_locked_pointer_v1_listener listener{
        .locked = [](void *data, zwp_locked_pointer_v1 *) { ++static_cast<Held *>(data)->locked; },
        .unlocked = [](void *data,
                       zwp_locked_pointer_v1 *) { ++static_cast<Held *>(data)->unlocked; }};
    auto *pointer_lock = zwp_pointer_constraints_v1_lock_pointer(
        window.constraints, window.surface, window.pointer, nullptr,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(pointer_lock, &listener, &held);
    REQUIRE(connection.wait(window, [&] { return held.locked == 1; }) && seat.locked);
    {
        LockScreen screen;
        REQUIRE(test.lock_with(screen));
        REQUIRE(connection.wait(window, [&] { return held.unlocked == 1; }) && !seat.locked);
        const double x = seat.x;
        part3_input_relative(seat.devices.get(), 5, 0, 5, 0);
        REQUIRE(seat.x == x + 5);
        REQUIRE(connection.wait(screen.client,
                                [&] { return screen.client.pointer_surface != nullptr; }));
        REQUIRE(connection.roundtrip(window) && held.locked == 1);
        REQUIRE(unlock(screen));
    }
    zwp_locked_pointer_v1_destroy(pointer_lock);

    // The picture that an app gave the cursor goes, and it can't set a new one.
    const auto point = [&] {
        seat.x = geometry.x + 30;
        seat.y = geometry.y + 20;
        part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
        return connection.wait(window, [&] { return window.pointer_surface == window.surface; });
    };
    REQUIRE(point());
    static std::uint32_t enter_serial;
    enter_serial = 0;
    auto *watching = wl_seat_get_pointer(window.seat);
    static const auto enters = [] {
        auto copy = pointer_listener;
        copy.enter = [](void *, wl_pointer *, std::uint32_t serial, wl_surface *, wl_fixed_t,
                        wl_fixed_t) { enter_serial = serial; };
        copy.leave = [](void *, wl_pointer *, std::uint32_t, wl_surface *) {};
        copy.motion = [](void *, wl_pointer *, std::uint32_t, wl_fixed_t, wl_fixed_t) {};
        copy.button = [](void *, wl_pointer *, std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t) {};
        return copy;
    }();
    wl_pointer_add_listener(watching, &enters, nullptr);
    REQUIRE(connection.wait(window, [&] { return enter_serial != 0; }));
    Subsurface cursor;
    cursor.surface = wl_compositor_create_surface(window.compositor);
    wl_pointer_set_cursor(watching, enter_serial, cursor.surface, 0, 0);
    REQUIRE(connection.attach_subsurface(window, cursor, 8, 8, icon_color));
    REQUIRE(connection.wait(window, [&] { return seat.cursor != nullptr; }));
    LockScreen screen;
    REQUIRE(test.lock_with(screen) && !seat.cursor);
    wl_pointer_set_cursor(watching, enter_serial, cursor.surface, 0, 0);
    REQUIRE(connection.attach_subsurface(window, cursor, 8, 8, blue));
    REQUIRE(connection.roundtrip(window) && !seat.cursor);
    REQUIRE(unlock(screen));
    wl_pointer_release(watching);
    return test.clean();
}

// An input method with its own popup, keyboard grab and virtual keyboard, such as
// an on-screen keyboard, and the text field it writes to.
struct InputMethod {
    ~InputMethod() {
        if (grab) {
            zwp_input_method_keyboard_grab_v2_release(grab);
        }
        if (popup) {
            zwp_input_popup_surface_v2_destroy(popup);
        }
        if (typist) {
            zwp_virtual_keyboard_v1_destroy(typist);
        }
        if (method) {
            zwp_input_method_v2_destroy(method);
        }
        if (field) {
            zwp_text_input_v3_destroy(field);
        }
        for (auto *proxy :
             {reinterpret_cast<wl_proxy *>(methods), reinterpret_cast<wl_proxy *>(typists),
              reinterpret_cast<wl_proxy *>(fields)}) {
            if (proxy) {
                wl_proxy_destroy(proxy);
            }
        }
    }

    bool start(Connection &connection, Client &window) {
        static const wl_registry_listener listener{
            .global =
                [](void *data, wl_registry *registry, std::uint32_t name, const char *interface,
                   std::uint32_t) {
                    auto &self = *static_cast<InputMethod *>(data);
                    const std::string_view wanted(interface);
                    if (wanted == zwp_input_method_manager_v2_interface.name) {
                        self.methods = static_cast<zwp_input_method_manager_v2 *>(wl_registry_bind(
                            registry, name, &zwp_input_method_manager_v2_interface, 1));
                    } else if (wanted == zwp_virtual_keyboard_manager_v1_interface.name) {
                        self.typists =
                            static_cast<zwp_virtual_keyboard_manager_v1 *>(wl_registry_bind(
                                registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
                    } else if (wanted == zwp_text_input_manager_v3_interface.name) {
                        self.field_global = name;
                    }
                },
            .global_remove = global_remove};
        REQUIRE(connection.connect(client));
        const std::unique_ptr<wl_registry, decltype(&wl_registry_destroy)> registry(
            wl_display_get_registry(client.display), wl_registry_destroy);
        wl_registry_add_listener(registry.get(), &listener, this);
        REQUIRE(connection.roundtrip(client) && methods && typists && field_global);

        static const zwp_input_method_v2_listener events{
            .activate = [](void *data, auto *) { static_cast<InputMethod *>(data)->active = true; },
            .deactivate = [](void *data,
                             auto *) { static_cast<InputMethod *>(data)->active = false; },
            .surrounding_text = [](void *, auto *, const char *, std::uint32_t, std::uint32_t) {},
            .text_change_cause = [](void *, auto *, std::uint32_t) {},
            .content_type = [](void *, auto *, std::uint32_t, std::uint32_t) {},
            .done = [](void *data, auto *) { ++static_cast<InputMethod *>(data)->serial; },
            .unavailable = [](void *, auto *) {}};
        method = zwp_input_method_manager_v2_get_input_method(methods, client.seat);
        zwp_input_method_v2_add_listener(method, &events, this);
        typist = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(typists, client.seat);
        const std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> context(
            xkb_context_new(XKB_CONTEXT_NO_FLAGS), xkb_context_unref);
        const std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)> keymap(
            xkb_keymap_new_from_names(context.get(), nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS),
            xkb_keymap_unref);
        REQUIRE(keymap);
        const std::unique_ptr<char, decltype(&std::free)> text(
            xkb_keymap_get_as_string(keymap.get(), XKB_KEYMAP_FORMAT_TEXT_V1), std::free);
        const auto size = std::strlen(text.get()) + 1;
        const seaside::StorageFd fd(memfd_create("keymap", MFD_CLOEXEC));
        REQUIRE(fd.get() >= 0 && write(fd.get(), text.get(), size) == static_cast<ssize_t>(size));
        zwp_virtual_keyboard_v1_keymap(typist, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd.get(),
                                       static_cast<std::uint32_t>(size));

        static const auto field_events = [] {
            zwp_text_input_v3_listener events{};
            events.enter = [](void *data, zwp_text_input_v3 *field, wl_surface *) {
                ++static_cast<InputMethod *>(data)->enters;
                enable(field);
            };
            events.leave = [](void *, zwp_text_input_v3 *, wl_surface *) {};
            events.preedit_string = [](void *, zwp_text_input_v3 *, const char *, std::int32_t,
                                       std::int32_t) {};
            events.commit_string = [](void *data, zwp_text_input_v3 *, const char *text) {
                static_cast<InputMethod *>(data)->written = text ? text : "";
            };
            events.delete_surrounding_text = [](void *, zwp_text_input_v3 *, std::uint32_t,
                                                std::uint32_t) {};
            events.done = [](void *, zwp_text_input_v3 *, std::uint32_t) {};
            return events;
        }();
        fields = static_cast<zwp_text_input_manager_v3 *>(wl_registry_bind(
            window.registry, field_global, &zwp_text_input_manager_v3_interface, 1));
        field = zwp_text_input_manager_v3_get_text_input(fields, window.seat);
        zwp_text_input_v3_add_listener(field, &field_events, this);
        return connection.wait(window, [&] { return enters == 1; }) &&
               connection.roundtrip(window) && connection.wait(client, [&] { return active; });
    }
    static void enable(zwp_text_input_v3 *field) {
        zwp_text_input_v3_enable(field);
        zwp_text_input_v3_set_cursor_rectangle(field, 0, 0, 2, 10);
        zwp_text_input_v3_commit(field);
    }
    bool type(Connection &connection, std::uint32_t key) const {
        zwp_virtual_keyboard_v1_key(typist, 1, key, WL_KEYBOARD_KEY_STATE_PRESSED);
        zwp_virtual_keyboard_v1_key(typist, 2, key, WL_KEYBOARD_KEY_STATE_RELEASED);
        return connection.roundtrip(const_cast<Client &>(client));
    }
    void write_text(const char *text) const {
        zwp_input_method_v2_commit_string(method, text);
        zwp_input_method_v2_commit(method, serial);
    }
    void grab_keyboard() {
        static const zwp_input_method_keyboard_grab_v2_listener events{
            .keymap = [](void *, auto *, std::uint32_t, int fd, std::uint32_t) { close(fd); },
            .key =
                [](void *data, auto *, std::uint32_t, std::uint32_t, std::uint32_t,
                   std::uint32_t state) {
                    static_cast<InputMethod *>(data)->grabbed +=
                        state == WL_KEYBOARD_KEY_STATE_PRESSED;
                },
            .modifiers = [](void *, auto *, std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {},
            .repeat_info = [](void *, auto *, std::int32_t, std::int32_t) {}};
        grab = zwp_input_method_v2_grab_keyboard(method);
        zwp_input_method_keyboard_grab_v2_add_listener(grab, &events, this);
    }

    Client client;
    zwp_input_method_manager_v2 *methods = nullptr;
    zwp_virtual_keyboard_manager_v1 *typists = nullptr;
    zwp_text_input_manager_v3 *fields = nullptr;
    zwp_input_method_v2 *method = nullptr;
    zwp_virtual_keyboard_v1 *typist = nullptr;
    zwp_input_method_keyboard_grab_v2 *grab = nullptr;
    zwp_input_popup_surface_v2 *popup = nullptr;
    zwp_text_input_v3 *field = nullptr;
    std::uint32_t field_global = 0, serial = 0;
    unsigned enters = 0, grabbed = 0;
    std::string written;
    bool active = false;
};

// Input methods reach neither the hidden text field nor the password.
bool run_lock_input_method(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    InputMethod method;
    REQUIRE(method.start(connection, window));
    REQUIRE(method.type(connection, KEY_A) &&
            connection.wait(window, [&] { return window.keys == 1; }));
    method.write_text("before");
    REQUIRE(connection.roundtrip(method.client) &&
            connection.wait(window, [&] { return method.written == "before"; }));
    Subsurface candidates;
    candidates.surface = wl_compositor_create_surface(method.client.compositor);
    method.popup = zwp_input_method_v2_get_input_popup_surface(method.method, candidates.surface);
    REQUIRE(connection.attach_subsurface(method.client, candidates, 30, 20, icon_color));
    REQUIRE(test.shows(window, 0, icon_color));
    method.grab_keyboard();
    REQUIRE(connection.roundtrip(method.client));
    test.seat.key(KEY_B);
    REQUIRE(connection.wait(method.client, [&] { return method.grabbed == 1; }) &&
            connection.roundtrip(window) && window.keys == 1);
    // Held in the input method while the lock begins.
    test.seat.key_state(KEY_C, true);
    REQUIRE(connection.wait(method.client, [&] { return method.grabbed == 2; }));

    LockScreen screen;
    REQUIRE(test.lock_with(screen));
    REQUIRE(connection.wait(method.client, [&] { return !method.active; }));
    test.seat.key_state(KEY_C, false);
    test.seat.key(KEY_D);
    REQUIRE(method.type(connection, KEY_E));
    zwp_virtual_keyboard_v1_modifiers(method.typist, 1u << 6, 0, 0, 0);
    REQUIRE(method.type(connection, KEY_Q));
    zwp_virtual_keyboard_v1_modifiers(method.typist, 0, 0, 0, 0);
    method.write_text("hidden");
    REQUIRE(connection.attach_subsurface(method.client, candidates, 30, 20, blue));
    // The field asks for the input method again, and so does the lock screen's.
    InputMethod::enable(method.field);
    REQUIRE(connection.roundtrip(window) && connection.roundtrip(method.client));
    REQUIRE(screen.has_keyboard());
    auto *fields = static_cast<zwp_text_input_manager_v3 *>(wl_registry_bind(
        screen.client.registry, method.field_global, &zwp_text_input_manager_v3_interface, 1));
    auto *password = zwp_text_input_manager_v3_get_text_input(fields, screen.client.seat);
    REQUIRE(connection.roundtrip(screen.client));
    InputMethod::enable(password);
    REQUIRE(connection.roundtrip(screen.client) && connection.roundtrip(method.client));
    test.seat.key(KEY_F);
    REQUIRE(connection.roundtrip(screen.client) && connection.roundtrip(method.client));
    zwp_text_input_v3_destroy(password);
    zwp_text_input_manager_v3_destroy(fields);
    REQUIRE(!method.active && method.grabbed == 2 && method.written == "before");
    REQUIRE(window.keys == 1 && !window.close_requested && test.seat.desktop_shortcuts == 0);
    REQUIRE(connection.wait(screen.client, [&] { return screen.released.size() == 2; }));
    REQUIRE((screen.pressed == std::vector<std::uint32_t>{KEY_D, KEY_F}) &&
            screen.pressed == screen.released);

    screen.unlock();
    REQUIRE(connection.wait(window, [&] { return method.enters == 2; }));
    REQUIRE(connection.roundtrip(window) &&
            connection.wait(method.client, [&] { return method.active; }));
    method.write_text("after");
    REQUIRE(connection.roundtrip(method.client) &&
            connection.wait(window, [&] { return method.written == "after"; }));
    return test.clean();
}

// Nothing can act on the desktop: no shortcut action, no taskbar, no app and no
// panel, whether it was there before or comes later.
bool run_lock_requests(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &desktop = test.desktop;
    Client window, other;
    WindowId id{}, other_id{};
    REQUIRE(test.map(other, other_id, 40, green, "other"));
    REQUIRE(test.map(window, id, 40, red, "secret") && test.shows(window, 0, red));
    Taskbar bar;
    REQUIRE(bar.start(connection));
    REQUIRE(connection.wait(bar.client, [&] { return bar.find("secret") && bar.settled(); }));
    WorkspaceBar workspaces;
    REQUIRE(workspaces.start(connection) && connection.roundtrip(workspaces.client));
    CaptureList thumbnails;
    thumbnails.bind(bar.client);
    REQUIRE(connection.wait(bar.client, [&] { return !thumbnails.title.empty(); }));
    const auto thumbnail_titles = thumbnails.titles;
    Layer panel;
    panel.create(window, window.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 40, 20, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        panel.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    REQUIRE(map_layer(connection, window, panel, 40, 20, icon_color));
    REQUIRE(connection.wait(window, [&] { return window.keyboard_surface == panel.surface; }));
    REQUIRE(test.shows(window, 0, icon_color));
    std::string token;
    const xdg_activation_token_v1_listener token_listener{.done = token_created};
    auto *asking = xdg_activation_v1_get_activation_token(other.activation);
    xdg_activation_token_v1_add_listener(asking, &token_listener, &token);
    xdg_activation_token_v1_set_surface(asking, other.surface);
    xdg_activation_token_v1_commit(asking);
    REQUIRE(connection.wait(other, [&] { return !token.empty(); }));
    xdg_activation_token_v1_destroy(asking);

    LockScreen screen;
    REQUIRE(test.lock_with(screen));
    REQUIRE(connection.roundtrip(window) && !window.keyboard_surface);
    const auto workspace = desktop.windows().focused_workspace();
    const auto before = desktop.windows().view(id).geometry;

    for (const auto &entry : seaside::action_names()) {
        Action request{};
        request.kind = entry.kind;
        request.argument = 2;
        const auto result = desktop.dispatch(request, 0, id);
        if (result || result.error() != seaside::DesktopActionError::locked) {
            std::fprintf(stderr, "%.*s works while locked\n", static_cast<int>(entry.name.size()),
                         entry.name.data());
            return false;
        }
    }
    const auto refused = [](const std::expected<bool, seaside::DesktopActionError> &result) {
        return !result && result.error() == seaside::DesktopActionError::locked;
    };
    REQUIRE(refused(desktop.focus_window(other_id)));
    REQUIRE(refused(desktop.move_background_window(other_id, 3)));
    REQUIRE(refused(desktop.set_window_fullscreen(id, true)));
    REQUIRE(refused(desktop.set_window_maximized(id, true)));
    REQUIRE(!desktop.button(id, BTN_LEFT, true, super, 40, 45));

    auto *listed = bar.handle("secret");
    zwlr_foreign_toplevel_handle_v1_activate(listed, bar.client.seat);
    zwlr_foreign_toplevel_handle_v1_set_fullscreen(listed, nullptr);
    zwlr_foreign_toplevel_handle_v1_set_maximized(listed);
    zwlr_foreign_toplevel_handle_v1_close(listed);
    ext_workspace_handle_v1_activate(workspaces.workspaces[4]->handle);
    ext_workspace_manager_v1_commit(workspaces.manager);
    xdg_activation_v1_activate(other.activation, token.c_str(), other.surface);
    REQUIRE(connection.roundtrip(bar.client) && connection.roundtrip(workspaces.client) &&
            connection.roundtrip(other) && connection.roundtrip(window));
    REQUIRE(!window.close_requested && !window.configured.fullscreen &&
            !window.configured.maximized);
    REQUIRE(desktop.windows().focused_workspace() == workspace);
    REQUIRE(desktop.windows().view(id).geometry == before);
    REQUIRE(!desktop.windows().window_flags(other_id).attention);

    // A late panel that wants the keyboard, and a late window.
    Layer late_panel;
    late_panel.create(other, other.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                      ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 40,
                      20, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        late_panel.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    REQUIRE(map_layer(connection, other, late_panel, 40, 20, icon_color));
    Client late;
    REQUIRE(connection.connect(late) && connection.open(late));
    xdg_toplevel_set_title(late.toplevel, "late secret");
    REQUIRE(connection.attach(late, 60, 40, true, blue));
    xdg_toplevel_set_title(window.toplevel, "new secret");
    REQUIRE(connection.roundtrip(window) && test.run(late, 250));
    REQUIRE(!late.keyboard_surface);
    REQUIRE(connection.roundtrip(other) && !other.keyboard_surface);
    REQUIRE(connection.roundtrip(screen.client) && screen.has_keyboard());
    test.seat.click(20, 10);
    REQUIRE(connection.wait(screen.client, [&] { return screen.client.button_releases == 1; }));

    // Titles stay behind the lock as well.
    REQUIRE(connection.roundtrip(bar.client));
    REQUIRE(bar.find("secret") && !bar.find("new secret") && !bar.find("late secret"));
    REQUIRE(thumbnails.titles == thumbnail_titles + 1 && thumbnails.title.empty());
    REQUIRE(test.clean());

    late_panel.destroy();
    panel.destroy();
    REQUIRE(connection.roundtrip(window) && connection.roundtrip(other));
    screen.unlock();
    REQUIRE(connection.wait(bar.client, [&] {
        return bar.find("new secret") && bar.find("late secret") && !bar.find("secret");
    }));
    REQUIRE(connection.wait(bar.client, [&] { return !thumbnails.title.empty(); }));
    REQUIRE(connection.wait(late, [&] { return desktop.keyboard_window().has_value(); }));
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    return test.clean();
}

// One reader of a capture source that checks everything it is given.
struct Recorder {
    ~Recorder() {
        if (frame) {
            ext_image_copy_capture_frame_v1_destroy(frame);
        }
        if (session) {
            ext_image_copy_capture_session_v1_destroy(session);
        }
        if (buffer) {
            wl_buffer_destroy(buffer);
        }
        if (pixels) {
            munmap(pixels, size);
        }
    }
    bool open(Connection &connection, Client &client, ext_image_capture_source_v1 *source) {
        static const ext_image_copy_capture_session_v1_listener listener{
            .buffer_size =
                [](void *data, auto *, std::uint32_t width, std::uint32_t height) {
                    auto &self = *static_cast<Recorder *>(data);
                    self.width = static_cast<int>(width);
                    self.height = static_cast<int>(height);
                },
            .shm_format = [](void *, auto *, std::uint32_t) {},
            .dmabuf_device = [](void *, auto *, wl_array *) {},
            .dmabuf_format = [](void *, auto *, std::uint32_t, wl_array *) {},
            .done = [](void *data, auto *) { static_cast<Recorder *>(data)->ready = true; },
            .stopped = [](void *data, auto *) { static_cast<Recorder *>(data)->stopped = true; }};
        session =
            ext_image_copy_capture_manager_v1_create_session(client.capture_sessions, source, 0);
        ext_image_copy_capture_session_v1_add_listener(session, &listener, this);
        ext_image_capture_source_v1_destroy(source);
        REQUIRE(connection.wait(client, [&] { return ready || stopped; }));
        if (stopped) {
            return true;
        }
        size = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
        const seaside::StorageFd fd(memfd_create("recorder", MFD_CLOEXEC));
        REQUIRE(fd.get() >= 0 && ftruncate(fd.get(), static_cast<off_t>(size)) == 0);
        void *memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
        REQUIRE(memory != MAP_FAILED);
        pixels = static_cast<std::uint32_t *>(memory);
        auto *pool = wl_shm_create_pool(client.shm, fd.get(), static_cast<std::int32_t>(size));
        buffer =
            wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        return true;
    }
    void request() {
        static const ext_image_copy_capture_frame_v1_listener listener{
            .transform = [](void *, auto *, std::uint32_t) {},
            .damage = [](void *, auto *, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
            .presentation_time = [](void *, auto *, std::uint32_t, std::uint32_t, std::uint32_t) {},
            .ready =
                [](void *data, auto *frame) {
                    auto &self = *static_cast<Recorder *>(data);
                    self.seen.clear();
                    for (std::size_t i = 0; i < self.size / 4; ++i) {
                        self.seen.insert(self.pixels[i] & 0xffffff);
                    }
                    ++self.frames;
                    ext_image_copy_capture_frame_v1_destroy(frame);
                    self.frame = nullptr;
                    if (self.streaming) {
                        self.request();
                    }
                },
            .failed =
                [](void *data, auto *frame, std::uint32_t) {
                    auto &self = *static_cast<Recorder *>(data);
                    ++self.failures;
                    ext_image_copy_capture_frame_v1_destroy(frame);
                    self.frame = nullptr;
                }};
        std::fill_n(pixels, size / 4, 0);
        frame = ext_image_copy_capture_session_v1_create_frame(session);
        ext_image_copy_capture_frame_v1_add_listener(frame, &listener, this);
        ext_image_copy_capture_frame_v1_attach_buffer(frame, buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, width, height);
        ext_image_copy_capture_frame_v1_capture(frame);
    }
    bool locked_picture() const {
        return std::ranges::all_of(seen, [](std::uint32_t rgb) {
            return rgb == 0 || rgb == lock_color || abandoned_color(rgb);
        });
    }

    ext_image_copy_capture_session_v1 *session = nullptr;
    ext_image_copy_capture_frame_v1 *frame = nullptr;
    wl_buffer *buffer = nullptr;
    std::uint32_t *pixels = nullptr;
    std::size_t size = 0;
    int width = 0, height = 0;
    std::set<std::uint32_t> seen;
    unsigned frames = 0, failures = 0;
    bool ready = false, stopped = false, streaming = false;
};

// Screenshots and streams of a monitor show the lock screen. Those of a window
// stop until the session is unlocked.
bool run_lock_capture(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window, viewer;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    REQUIRE(connection.connect(viewer) && viewer.capture_list_global);
    static ext_foreign_toplevel_image_capture_source_manager_v1 *windows;
    windows = nullptr;
    static const wl_registry_listener finder{
        .global =
            [](void *, wl_registry *registry, std::uint32_t name, const char *interface,
               std::uint32_t) {
                if (std::strcmp(
                        interface,
                        ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) == 0) {
                    windows = static_cast<ext_foreign_toplevel_image_capture_source_manager_v1 *>(
                        wl_registry_bind(
                            registry, name,
                            &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1));
                }
            },
        .global_remove = global_remove};
    const std::unique_ptr<wl_registry, decltype(&wl_registry_destroy)> registry(
        wl_display_get_registry(viewer.display), wl_registry_destroy);
    wl_registry_add_listener(registry.get(), &finder, nullptr);
    CaptureList list;
    list.bind(viewer);
    REQUIRE(connection.wait(viewer, [&] { return windows && list.handle; }));

    Recorder monitor, thumbnail;
    REQUIRE(monitor.open(connection, viewer,
                         ext_output_image_capture_source_manager_v1_create_source(
                             viewer.capture_sources, viewer.outputs[0])));
    REQUIRE(thumbnail.open(
        connection, viewer,
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(windows, list.handle)));
    monitor.streaming = thumbnail.streaming = true;
    monitor.request();
    thumbnail.request();
    REQUIRE(connection.repaint_surface(window, 100, 60, green));
    REQUIRE(connection.wait(
        viewer, [&] { return monitor.seen.contains(green) && thumbnail.seen.contains(green); }));

    // New content is on its way to both when the lock comes.
    REQUIRE(connection.queue_paint(window, 100, 60, blue));
    LockScreen screen;
    REQUIRE(screen.connect(connection));
    screen.request();
    wl_display_flush(window.display);
    REQUIRE(connection.wait(screen.client, [&] { return test.lock->active(); }));
    // What the viewer reads from here on was sent after the lock began, except
    // for what waited in its socket.
    REQUIRE(connection.roundtrip(viewer));
    auto monitor_frames = monitor.frames, thumbnails = thumbnail.frames;
    REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
    REQUIRE(screen.cover(connection));
    REQUIRE(connection.wait(viewer, [&] {
        return monitor.frames > monitor_frames && monitor.seen == std::set{lock_color};
    }));
    for (int i = 0; i < 20; ++i) {
        REQUIRE(connection.repaint_surface(window, 100, 60, i % 2 ? red : green));
        REQUIRE(screen.paint(connection, screen.screens.front()));
        REQUIRE(connection.roundtrip(viewer) && monitor.locked_picture());
    }
    REQUIRE(test.run(viewer, 100));
    REQUIRE(monitor.frames > monitor_frames && monitor.locked_picture());
    REQUIRE(thumbnail.frames == thumbnails && !thumbnail.stopped);

    // New captures: the monitor still works, the window is refused.
    Recorder late_monitor, late_thumbnail;
    REQUIRE(late_monitor.open(connection, viewer,
                              ext_output_image_capture_source_manager_v1_create_source(
                                  viewer.capture_sources, viewer.outputs[0])));
    late_monitor.request();
    REQUIRE(connection.wait(viewer, [&] { return late_monitor.frames == 1; }));
    REQUIRE(late_monitor.seen == std::set{lock_color});
    REQUIRE(late_thumbnail.open(
        connection, viewer,
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(windows, list.handle)));
    REQUIRE(late_thumbnail.stopped);

    // The older protocol, which grim falls back to.
    struct Shot {
        wl_buffer *buffer;
        bool ready = false, failed = false;
    } shot{late_monitor.buffer};
    static const zwlr_screencopy_frame_v1_listener listener{
        .buffer =
            [](void *data, auto *frame, std::uint32_t, std::uint32_t, std::uint32_t,
               std::uint32_t) {
                zwlr_screencopy_frame_v1_copy(frame, static_cast<Shot *>(data)->buffer);
            },
        .flags = [](void *, auto *, std::uint32_t) {},
        .ready = [](void *data, auto *, std::uint32_t, std::uint32_t,
                    std::uint32_t) { static_cast<Shot *>(data)->ready = true; },
        .failed = [](void *data, auto *) { static_cast<Shot *>(data)->failed = true; },
        .damage = nullptr,
        .linux_dmabuf = nullptr,
        .buffer_done = nullptr};
    std::fill_n(late_monitor.pixels, late_monitor.size / 4, 0);
    auto *frame =
        zwlr_screencopy_manager_v1_capture_output(viewer.screencopy, 1, viewer.outputs[0]);
    zwlr_screencopy_frame_v1_add_listener(frame, &listener, &shot);
    REQUIRE(connection.wait(viewer, [&] { return shot.ready || shot.failed; }) && shot.ready);
    zwlr_screencopy_frame_v1_destroy(frame);
    REQUIRE(std::ranges::all_of(std::span(late_monitor.pixels, late_monitor.size / 4),
                                [](std::uint32_t rgb) { return (rgb & 0xffffff) == lock_color; }));
    REQUIRE(test.clean());

    // After unlocking, both go on where they were.
    REQUIRE(connection.repaint_surface(window, 100, 60, blue));
    screen.unlock();
    REQUIRE(connection.wait(
        viewer, [&] { return monitor.seen.contains(blue) && thumbnail.seen.contains(blue); }));
    ext_foreign_toplevel_image_capture_source_manager_v1_destroy(windows);
    return test.clean();
}

// A fullscreen game whose own pictures go straight to the monitor.
bool run_lock_scanout(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    part3_output_allow_scanout(test.left.get());
    auto *monitor = part3_output_handle(test.left.get());
    Client game;
    WindowId id{};
    REQUIRE(test.map(game, id, 40, red, "game"));
    fixture.scene.set_render_policy(true, SEASIDE_TEARING_ALWAYS, false, 4500);
    xdg_toplevel_set_fullscreen(game.toplevel, nullptr);
    REQUIRE(connection.wait(game, [&] { return game.configured.fullscreen; }));
    const auto mode = [&] {
        return std::string_view(fixture.scene.render_status(monitor).presentation_mode);
    };
    const auto draw_until_scanout = [&] {
        // The mode is that of the last frame on the monitor. That can still be
        // an older one, such as the bare wallpaper.
        const auto shown = [&] { return mode() == "scanout" && test.watches[0]->only(green); };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!shown() && std::chrono::steady_clock::now() < deadline) {
            REQUIRE(connection.attach_configured(game, green));
        }
        return shown();
    };
    REQUIRE(draw_until_scanout());
    for (int round = 0; round < 3; ++round) {
        LockScreen screen;
        REQUIRE(screen.connect(connection));
        REQUIRE(connection.queue_paint(game, game.configured.width, game.configured.height, blue));
        wl_display_flush(game.display);
        test.confirmed = false;
        screen.request();
        REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
        REQUIRE(mode() == "composed");
        for (int i = 0; i < 40; ++i) {
            REQUIRE(connection.attach_configured(game, i % 2 ? red : green));
        }
        REQUIRE(screen.cover(connection));
        REQUIRE(connection.wait(screen.client, [&] { return test.watches[0]->only(lock_color); }));
        for (int i = 0; i < 10; ++i) {
            REQUIRE(screen.paint(connection, screen.screens.front()));
        }
        REQUIRE(mode() == "composed" && test.clean());
        screen.unlock();
        REQUIRE(connection.wait(game, [&] { return !test.lock->active(); }));
        REQUIRE(draw_until_scanout());
    }
    return test.clean();
}

// A fullscreen game holds the pointer, and popups on the overlay layer show above
// it. The setting for that changes while the session is locked.
bool run_lock_overlays(const Fixture &fixture, seaside::Config config) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &seat = test.seat;
    const auto show_overlays = [&](bool shown) {
        config.render.overlays_over_fullscreen = shown;
        test.desktop.apply_config(config);
    };
    show_overlays(true);
    Client game;
    WindowId id{};
    REQUIRE(test.map(game, id, 40, red, "game") && test.shows(game, 0, red));
    REQUIRE(game.layers && game.constraints && game.outputs[0]);
    REQUIRE(test.desktop.set_window_fullscreen(id, true).value_or(false) &&
            connection.wait(game, [&] { return game.configured.fullscreen; }) &&
            connection.attach_configured(game, red));
    struct Held {
        unsigned locked = 0, unlocked = 0;
    } held;
    static const zwp_locked_pointer_v1_listener listener{
        .locked = [](void *data, zwp_locked_pointer_v1 *) { ++static_cast<Held *>(data)->locked; },
        .unlocked = [](void *data,
                       zwp_locked_pointer_v1 *) { ++static_cast<Held *>(data)->unlocked; }};
    const std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)>
        pointer_lock(zwp_pointer_constraints_v1_lock_pointer(
                         game.constraints, game.surface, game.pointer, nullptr,
                         ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
                     zwp_locked_pointer_v1_destroy);
    zwp_locked_pointer_v1_add_listener(pointer_lock.get(), &listener, &held);
    REQUIRE(connection.wait(game, [&] { return held.locked == 1; }) && seat.locked);
    const auto open = [&](Layer &layer, std::uint32_t side, std::uint32_t keyboard) {
        layer.create(game, game.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | side, 40, 10, 0);
        zwlr_layer_surface_v1_set_keyboard_interactivity(layer.role, keyboard);
        return map_layer(connection, game, layer, 40, 10, blue);
    };
    // The game keeps the pointer while a popup is above it.
    Layer volume;
    REQUIRE(open(volume, ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, 0) && test.shows(game, 0, blue));
    REQUIRE(connection.roundtrip(game) && held.unlocked == 0 && seat.locked);

    LockScreen screen;
    REQUIRE(test.lock_with(screen));
    REQUIRE(connection.wait(game, [&] { return held.unlocked == 1; }) && !seat.locked);
    Layer launcher;
    const auto nothing_shows = [&] {
        const auto keys = screen.released.size();
        const auto buttons = screen.client.button_releases;
        REQUIRE(connection.repaint_surface(game, 160, 90, red));
        seat.click(150, 5);
        seat.click(5, 5);
        seat.key(KEY_A);
        REQUIRE(connection.wait(screen.client, [&] { return screen.released.size() == keys + 1; }));
        REQUIRE(screen.client.button_releases == buttons + 2 && screen.has_keyboard());
        REQUIRE(test.run(game, 60) && test.watches[0]->only(lock_color));
        REQUIRE(!game.keyboard_surface && !game.pointer_surface && !seat.locked);
        return true;
    };
    REQUIRE(nothing_shows());
    // One more opens, and it asks for the keyboard.
    REQUIRE(open(launcher, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
                 ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE));
    REQUIRE(nothing_shows());
    for (const bool shown : {false, true}) {
        show_overlays(shown);
        REQUIRE(nothing_shows());
    }
    // The same without a lock screen.
    screen.kill();
    REQUIRE(connection.wait(game, [&] { return test.watches[0]->abandoned(); }));
    show_overlays(false);
    show_overlays(true);
    seat.click(150, 5);
    seat.key(KEY_A);
    REQUIRE(test.run(game, 60) && test.watches[0]->abandoned());
    REQUIRE(!game.keyboard_surface && !game.pointer_surface && !seat.locked && game.keys == 0);

    LockScreen second;
    REQUIRE(test.lock_with(second));
    second.unlock();
    REQUIRE(connection.wait(game, [&] { return game.keyboard_surface == launcher.surface; }));
    REQUIRE(test.shows(game, 0, blue));
    launcher.destroy();
    REQUIRE(connection.wait(game, [&] { return game.keyboard_surface == game.surface; }));
    seat.x = 80;
    seat.y = 45;
    part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
    REQUIRE(connection.wait(game, [&] { return held.locked == 2; }) && seat.locked);
    return test.clean();
}

// A blurred desktop is still the desktop. Nobody gets to see it, not even
// through a see-through lock screen that asks for blur itself.
bool run_lock_blur(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &scene = fixture.scene;
    const auto effect = seaside::BackgroundEffect::create(fixture.display);
    REQUIRE(effect);
    effect->set_blur(true);
    scene.set_blur(true, 1, 2);
    auto *left = part3_output_handle(test.left.get());
    auto *right = part3_output_handle(test.right.get());
    const Screen left_picture(test.left.get()), right_picture(test.right.get());
    Client desk;
    Effects wishes;
    REQUIRE(connection.connect(desk) && desk.layers && wishes.bind(connection, desk));

    // Checkers on both monitors, with a blurred bar on one and a blurred popup
    // on the other.
    const auto show = [&](Layer &layer, const Paint &paint) {
        zwlr_layer_surface_v1_add_listener(layer.role, &layer_listener, &layer);
        wl_surface_commit(layer.surface);
        REQUIRE(connection.wait(desk, [&] { return layer.serial != 0; }));
        zwlr_layer_surface_v1_ack_configure(layer.role, layer.serial);
        return paint_argb(desk, layer.surface, layer.width, layer.height, paint);
    };
    const auto ask = [&](const Layer &layer, const WindowRect &box) {
        auto *object =
            ext_background_effect_manager_v1_get_background_effect(wishes.manager, layer.surface);
        set_blur_region(desk, object, {box});
        wl_surface_commit(layer.surface);
        return std::unique_ptr<ext_background_effect_surface_v1,
                               decltype(&ext_background_effect_surface_v1_destroy)>(
            object, ext_background_effect_surface_v1_destroy);
    };
    constexpr std::uint32_t top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    std::array<Layer, 2> backdrops;
    Layer bar, popup, late;
    for (std::size_t i = 0; i < backdrops.size(); ++i) {
        backdrops[i].create(desk, desk.outputs[i], ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, Stage::all,
                            0, 0, -1);
        REQUIRE(show(backdrops[i], checkers));
    }
    bar.create(desk, desk.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, top, 160, 16, 16);
    popup.create(desk, desk.outputs[1], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                 top | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, 40, 24, 0);
    REQUIRE(show(bar, solid(0)) && show(popup, solid(0)));
    const auto bar_blur = ask(bar, {0, 0, 160, 16}), popup_blur = ask(popup, {0, 0, 40, 24});
    const auto blurred = [&](const Screen &picture, const WindowRect &box) {
        const std::span boxes(&box, 1);
        return connection.wait(desk, [&] { return picture.blurred_only_in(boxes); }) ||
               picture.blurred_only_in(boxes, true);
    };
    REQUIRE(blurred(left_picture, {0, 0, 160, 16}) && blurred(right_picture, {120, 0, 40, 24}));
    REQUIRE(connection.roundtrip(desk));
    const auto left_before = left_picture.pixels(), right_before = right_picture.pixels();

    // Lets everything run, and expects the plain lock screen on both monitors.
    const auto only = [&](Client &client, std::uint32_t rgb) {
        const auto shown = [&] {
            return std::ranges::all_of(test.watches, [&](const auto &watch) {
                return !watch->output || watch->only(rgb);
            });
        };
        REQUIRE(connection.wait(client, shown) && test.run(client, 40) && shown());
        for (auto *output : {left, right}) {
            const char *reason = scene.render_status(output).fallback_reason;
            REQUIRE(!reason || !std::string_view(reason).contains("blur"));
        }
        return test.clean();
    };
    // Covers both monitors with glass that asks for blur.
    const auto glaze = [&](LockScreen &screen, Effects &wants) {
        REQUIRE(wants.bind(connection, screen.client));
        for (const auto &[name, output] : screen.outputs) {
            REQUIRE(screen.add_surface(connection, output));
            auto &pane = screen.screens.back();
            LockScreen::accept_size(pane);
            auto *object = ext_background_effect_manager_v1_get_background_effect(
                wants.manager, pane.view.surface);
            set_blur_region(screen.client, object, {{0, 0, pane.width, pane.height}});
            REQUIRE(paint_argb(screen.client, pane.view.surface, pane.width, pane.height,
                               solid(glass)));
        }
        return only(screen.client, glass_color);
    };

    // The desktop does nothing meanwhile, and gets its blur back all the same.
    {
        LockScreen screen;
        Effects wants;
        REQUIRE(test.lock_with(screen, false) && only(screen.client, 0));
        REQUIRE(glaze(screen, wants));
        for (auto &pane : screen.screens) {
            REQUIRE(paint_argb(screen.client, pane.view.surface, 160, 90, solid(0)));
        }
        REQUIRE(only(screen.client, 0));
        screen.unlock();
        REQUIRE(connection.wait(screen.client, [&] {
            return !test.lock->active() && left_picture.pixels() == left_before &&
                   right_picture.pixels() == right_before;
        }));
    }

    // The monitor that shows the blur refuses the first frames without it. The
    // desktop keeps moving, which asks for more frames.
    part8_async = {};
    part8_async.output = left;
    part8_async.reject_sync_next = 6;
    LockScreen screen;
    Effects wants;
    test.confirmed = false;
    REQUIRE(screen.connect(connection));
    screen.request();
    REQUIRE(connection.wait(screen.client, [&] { return test.lock->active(); }));
    for (int i = 0; part8_async.reject_sync_next; ++i) {
        REQUIRE(i < 1000 && !test.lock->status().locked && test.watches[0]->frames == 0);
        REQUIRE(paint_argb(desk, backdrops[0].surface, 160, 90,
                           solid(0xff000000 | (i % 2 ? red : green))));
        REQUIRE(connection.roundtrip(desk));
    }
    REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
    REQUIRE(test.blank_attempts == 0 && only(screen.client, 0));
    part8_async = {};
    REQUIRE(glaze(screen, wants));

    // Behind the lock, blur is switched off and on, bars draw and ask for other
    // regions, and another one opens.
    for (const bool enabled : {false, true}) {
        scene.set_blur(enabled, 1, 3);
        REQUIRE(only(desk, glass_color));
    }
    for (const auto &backdrop : backdrops) {
        REQUIRE(paint_argb(desk, backdrop.surface, 160, 90, checkers));
    }
    set_blur_region(desk, bar_blur.get(), {{16, 0, 32, 8}});
    REQUIRE(paint_argb(desk, bar.surface, 160, 16, solid(0)));
    popup.destroy();
    late.create(desk, desk.outputs[1], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, top, 160, 40, 0);
    REQUIRE(show(late, solid(0)));
    const auto late_blur = ask(late, {8, 8, 64, 32});
    REQUIRE(connection.roundtrip(desk) && only(desk, glass_color));

    // Nor does it show after the lock screen crashed, or on the way back.
    screen.kill();
    REQUIRE(connection.wait(
        desk, [&] { return test.watches[0]->abandoned() && test.watches[1]->abandoned(); }));
    LockScreen second;
    Effects second_wants;
    REQUIRE(test.lock_with(second, false) && glaze(second, second_wants));
    second.unlock();
    REQUIRE(connection.wait(desk, [&] { return !test.lock->active(); }));
    REQUIRE(blurred(left_picture, {16, 0, 32, 8}) && blurred(right_picture, {8, 8, 64, 32}));

    // A monitor that never takes another frame is switched off instead, and one
    // that shows blur can be unplugged.
    part8_async.output = left;
    part8_async.reject_sync_next = UINT32_MAX;
    LockScreen third;
    REQUIRE(test.lock_with(third, false) && test.blank_attempts == 1);
    test.remove(test.right.get());
    part8_async = {};
    REQUIRE(only(third.client, 0));
    third.unlock();
    REQUIRE(connection.wait(desk, [&] { return !test.lock->active(); }));
    REQUIRE(blurred(left_picture, {16, 0, 32, 8}));
    return test.clean();
}

// A monitor shows the desktop when the lock begins, and then takes no new frame.
bool run_lock_stuck_monitor(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    part8_async = {};
    part8_async.output = part3_output_handle(test.left.get());
    part8_async.reject_sync_next = UINT32_MAX;
    LockScreen screen;
    // At first the monitor can't be switched off either.
    test.can_blank = false;
    REQUIRE(screen.connect(connection));
    screen.request();
    REQUIRE(connection.wait(screen.client, [&] { return test.blank_attempts >= 2; }));
    REQUIRE(!screen.locked && !test.lock->status().locked);
    test.can_blank = true;
    REQUIRE(connection.wait(screen.client, [&] { return screen.locked == 1; }));
    REQUIRE(test.blank_attempts == 3 && test.clean());
    // It is on again and joins in as soon as it takes frames.
    REQUIRE(part8_async.output->enabled && !test.watches[0]->last.contains(red));
    part8_async = {};
    REQUIRE(screen.cover(connection));
    REQUIRE(connection.wait(screen.client, [&] {
        return test.watches[0]->only(lock_color) && test.watches[1]->only(lock_color);
    }));
    screen.unlock();
    REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    REQUIRE(test.shows(window, 0, red));
    return test.clean();
}

// A monitor that arrives while locked never shows a frame. It never showed the
// desktop either, so the next lock screen can still take over.
bool run_lock_takeover(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    LockScreen first;
    REQUIRE(test.lock_with(first));
    test.remove(test.right.get());
    auto dead = fixture.output();
    REQUIRE(dead);
    part8_async = {};
    part8_async.output = part3_output_handle(dead.get());
    part8_async.reject_sync_next = UINT32_MAX;
    REQUIRE(test.add(dead.get(), "dead", 160));
    REQUIRE(connection.wait(first.client, [&] { return part8_async.attempts > 0; }));
    REQUIRE(test.lock->status().locked && test.watches.back()->frames == 0);
    first.kill();
    REQUIRE(connection.wait(window, [&] { return !test.lock->status().lock_screen; }));
    LockScreen second;
    REQUIRE(second.connect(connection));
    second.request();
    REQUIRE(connection.wait(second.client, [&] { return second.locked == 1; }));
    second.unlock();
    REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    part8_async = {};
    test.remove(dead.get());
    return test.clean();
}

// Devices come and go with keys and buttons held down.
bool run_lock_devices(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &seat = test.seat;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    // The new device comes first, so the seat never loses its pointer capability,
    // which would make this client's wl_pointer inert.
    const auto replug = [&] {
        auto *fresh = part3_input_create(fixture.backend);
        seat.devices.reset(fresh);
        return !seat.input->snapshot().failed;
    };
    seat.key_state(KEY_LEFTSHIFT, true);
    seat.key_state(KEY_A, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.roundtrip(window));
    LockScreen screen;
    REQUIRE(test.lock_with(screen));
    REQUIRE(replug());
    REQUIRE(connection.roundtrip(screen.client));
    const auto keys = window.keys;
    seat.key(KEY_A);
    seat.click(60, 45);
    REQUIRE(connection.roundtrip(screen.client));
    REQUIRE(screen.pressed.size() == 1 && screen.client.depressed_modifiers == 0);
    REQUIRE(screen.client.button_releases == 1);
    // Unplug with keys down on the lock screen, then unlock.
    seat.key_state(KEY_LEFTSHIFT, true);
    seat.key_state(KEY_B, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.roundtrip(screen.client));
    REQUIRE(replug());
    screen.unlock();
    REQUIRE(connection.wait(window, [&] { return window.keyboard_surface == window.surface; }));
    REQUIRE(connection.roundtrip(window) && window.keys == keys);
    REQUIRE(window.depressed_modifiers == 0);
    seat.key(KEY_B);
    REQUIRE(connection.wait(window, [&] { return window.keys == keys + 1; }));
    // Unplug while locked, then unlock with no keyboard at all, and plug one in.
    LockScreen again;
    REQUIRE(test.lock_with(again));
    seat.key_state(KEY_C, true);
    seat.devices.reset();
    again.unlock();
    REQUIRE(connection.wait(window, [&] { return !test.lock->active(); }));
    seat.devices.reset(part3_input_create(fixture.backend));
    REQUIRE(connection.wait(window, [&] { return window.keyboard_surface == window.surface; }));
    seat.key(KEY_C);
    REQUIRE(connection.wait(window, [&] { return window.keys == keys + 2; }));
    // Lock with no keyboard, then plug one in and type the password.
    seat.devices.reset();
    LockScreen blind;
    REQUIRE(blind.connect(connection));
    test.confirmed = false;
    blind.request();
    REQUIRE(connection.wait(blind.client, [&] { return blind.locked == 1; }));
    REQUIRE(blind.cover(connection));
    seat.devices.reset(part3_input_create(fixture.backend));
    REQUIRE(connection.roundtrip(blind.client));
    seat.key(KEY_D);
    REQUIRE(connection.wait(blind.client, [&] { return blind.pressed.size() == 1; }));
    REQUIRE(connection.roundtrip(window) && window.keys == keys + 2);

    // An app can use up all files, and then a keyboard can't be set up. That must
    // not end the session, because the console behind it may be open.
    rlimit limit{};
    REQUIRE(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    const auto usual = std::exchange(limit.rlim_cur, 3);
    REQUIRE(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    const std::unique_ptr<part3_input, decltype(&part3_input_destroy)> unusable(
        part3_input_create(fixture.backend), part3_input_destroy);
    limit.rlim_cur = usual;
    REQUIRE(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    REQUIRE(unusable && !seat.input->snapshot().failed);
    seat.key(KEY_E);
    REQUIRE(connection.wait(blind.client, [&] { return blind.pressed.size() == 2; }));
    return test.clean();
}

// A long random walk over lock screens, apps, monitors and devices.
bool run_lock_random(const Fixture &fixture, unsigned seed, int steps) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &seat = test.seat;
    std::uint32_t random = seed * 2654435761U + 1;
    const auto roll = [&](std::uint32_t sides) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        return random % sides;
    };
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    std::list<LockScreen> lockers;
    bool present[2] = {true, true};
    bool active = false;
    auto keys = window.keys;
    std::string trail;
    unsigned lock_count = 0, recorded = 0;
    std::unique_ptr<Client> viewer;
    std::unique_ptr<Recorder> recorder;
    unsigned recorder_frames = 0;
    const auto check = [&](const char *what, bool may_unlock) {
        trail += what;
        trail += ' ';
        const bool now = test.lock->active();
        if (active && !now && !may_unlock) {
            std::fprintf(stderr, "Unlocked by %s\n", what);
            return false;
        }
        REQUIRE(test.clean());
        if (active && now) {
            REQUIRE(connection.roundtrip(window));
            REQUIRE(window.keys == keys && !window.keyboard_surface && !window.pointer_surface);
        }
        if (recorder) {
            REQUIRE(connection.roundtrip(*viewer));
            if (active && now && recorder->frames != recorder_frames) {
                ++recorded;
                REQUIRE(recorder->locked_picture());
            }
            recorder_frames = recorder->frames;
        }
        lock_count += !active && now;
        active = now;
        keys = window.keys;
        return true;
    };
    const auto drop = [&](std::list<LockScreen>::iterator gone) {
        gone->kill();
        lockers.erase(gone);
    };
    for (int step = 0; step < steps; ++step) {
        auto chosen = lockers.begin();
        if (!lockers.empty()) {
            std::advance(chosen, roll(static_cast<std::uint32_t>(lockers.size())));
        }
        const bool has = chosen != lockers.end();
        const char *what = "nothing";
        bool may_unlock = false, alive = true;
        switch (roll(23)) {
        case 20: {
            what = "config";
            auto config = seaside::default_config();
            config.window.tiling = roll(2);
            config.window.border_width = static_cast<int>(roll(4));
            test.desktop.apply_config(config);
            fixture.scene.set_config_error(
                roll(2) ? std::optional{seaside::Diagnostic{"config.toml", 3, 1, "render", "bad"}}
                        : std::nullopt);
            fixture.scene.set_render_policy(roll(2), SEASIDE_TEARING_ALWAYS, roll(2), 4500);
            fixture.scene.set_blur(roll(2), 0.5, 2);
            break;
        }
        case 21: {
            what = "record";
            recorder.reset();
            viewer = std::make_unique<Client>();
            REQUIRE(connection.connect(*viewer));
            // A sleeping monitor offers no format to record in.
            const auto awake = [&](bool there, const Output &output) {
                return !there || part3_output_handle(output.get())->enabled;
            };
            if (viewer->outputs[0] && awake(present[0], test.left) &&
                awake(present[1], test.right)) {
                recorder = std::make_unique<Recorder>();
                REQUIRE(recorder->open(connection, *viewer,
                                       ext_output_image_capture_source_manager_v1_create_source(
                                           viewer->capture_sources, viewer->outputs[0])));
                if (recorder->stopped) {
                    recorder.reset();
                } else {
                    recorder->streaming = true;
                    recorder->request();
                }
            }
            recorder_frames = 0;
            break;
        }
        case 22:
            // One client that leaves and comes back in the same breath.
            if (has && chosen->lock && chosen->locked && !chosen->finished) {
                what = "relock";
                may_unlock = true;
                chosen->unlock();
                chosen->locked = 0;
                test.confirmed = false;
                chosen->screens.clear();
                chosen->request();
                if (roll(2)) {
                    // And asks twice.
                    ext_session_lock_v1_destroy(ext_session_lock_manager_v1_lock(chosen->manager));
                }
                alive = connection.roundtrip(chosen->client);
            }
            break;
        case 0:
        case 1:
            if (lockers.size() < 3) {
                what = "lock";
                auto &fresh = lockers.emplace_back();
                REQUIRE(fresh.connect(connection));
                test.confirmed = test.lock->active() && test.confirmed;
                fresh.request();
                wl_display_flush(fresh.client.display);
                if (roll(2)) {
                    (void)connection.pump(window);
                }
            }
            break;
        case 2:
            if (has) {
                what = "kill";
                drop(chosen);
            }
            break;
        case 3:
        case 4:
        case 5:
            if (has && chosen->lock && !chosen->outputs.empty()) {
                what = "surface";
                const auto n = roll(static_cast<std::uint32_t>(chosen->outputs.size()));
                alive = chosen->add_surface(connection, chosen->outputs[n].second);
            }
            break;
        case 6:
        case 7:
        case 8:
            if (has && !chosen->screens.empty()) {
                auto &screen = *std::next(chosen->screens.begin(),
                                          roll(static_cast<std::uint32_t>(chosen->screens.size())));
                if (screen.serial && screen.role) {
                    what = "paint";
                    alive = chosen->paint(connection, screen);
                }
            }
            break;
        case 9:
            if (has && !chosen->screens.empty()) {
                auto &screen = chosen->screens.back();
                what = "bad-paint";
                switch (roll(3)) {
                case 0:
                    alive =
                        connection.attach_subsurface(chosen->client, screen.view, 7, 9, lock_color);
                    break;
                case 1:
                    wl_surface_attach(screen.view.surface, nullptr, 0, 0);
                    wl_surface_commit(screen.view.surface);
                    alive = connection.roundtrip(chosen->client);
                    break;
                default:
                    if (screen.role) {
                        ext_session_lock_surface_v1_ack_configure(screen.role, 12345678);
                    }
                    alive = connection.roundtrip(chosen->client);
                }
            }
            break;
        case 10:
            if (has && chosen->lock) {
                // It may still have to read that the session is locked.
                for (int i = 0; i < 2 && test.lock->status().locked && !chosen->locked; ++i) {
                    alive = alive && connection.roundtrip(chosen->client);
                }
                what = chosen->locked ? "unlock" : "early-unlock";
                const auto told = static_cast<std::ptrdiff_t>(test.statuses.size());
                may_unlock = chosen->locked;
                chosen->unlock();
                alive = alive && connection.roundtrip(chosen->client);
                // Or the session became locked right before the request arrived.
                may_unlock |= std::ranges::any_of(test.statuses | std::views::drop(told),
                                                  &seaside::SessionLock::Status::locked);
                may_unlock = may_unlock && !chosen->finished;
            }
            break;
        case 11:
            if (has && !chosen->screens.empty()) {
                what = "drop-surface";
                auto &screen = chosen->screens.front();
                if (screen.role) {
                    ext_session_lock_surface_v1_destroy(std::exchange(screen.role, nullptr));
                }
                if (roll(2)) {
                    chosen->screens.pop_front();
                }
                wl_display_flush(chosen->client.display);
            }
            break;
        case 12: {
            const auto n = roll(2);
            auto *output = n ? test.right.get() : test.left.get();
            if (present[n]) {
                what = "power";
                (void)part3_output_set_enabled(output, !part3_output_handle(output)->enabled);
                fixture.scene.schedule_frame(part3_output_handle(output));
            }
            break;
        }
        case 13: {
            const auto n = roll(2);
            auto &output = n ? test.right : test.left;
            what = present[n] ? "unplug" : "plug";
            if (present[n]) {
                test.remove(output.get());
                if (roll(2)) {
                    output.reset();
                }
            } else {
                if (!output) {
                    output = fixture.output();
                    REQUIRE(output);
                }
                (void)part3_output_set_enabled(output.get(), true);
                REQUIRE(test.add(output.get(), n ? "right" : "left", n ? 160 : 0));
            }
            present[n] = !present[n];
            break;
        }
        case 14: {
            const auto n = roll(2);
            if (present[n]) {
                what = "reject";
                part8_reject_next_frame(
                    part3_output_handle(n ? test.right.get() : test.left.get()));
            }
            break;
        }
        case 15:
            what = "input";
            if (test.lock->active()) {
                part3_input_relative(seat.devices.get(), 3, 1, 3, 1);
                seat.key(KEY_A + static_cast<int>(roll(5)));
                seat.key_state(KEY_LEFTMETA, true);
                seat.key(KEY_Q);
                seat.key_state(KEY_LEFTMETA, false);
                seat.click(60 + 160 * roll(2), 45);
            }
            break;
        case 16:
            what = "replug";
            seat.devices.reset();
            seat.devices.reset(part3_input_create(fixture.backend));
            break;
        case 17:
            what = "app";
            REQUIRE(connection.repaint_surface(window, 100, 60, roll(2) ? red : green));
            if (roll(2)) {
                Popup popup;
                (void)connection.open_popup(window, popup, nullptr, roll(2) ? 1 : 0, 0, nullptr,
                                            blue);
            }
            if (roll(3) == 0) {
                xdg_toplevel_set_fullscreen(window.toplevel, nullptr);
            } else {
                xdg_toplevel_unset_fullscreen(window.toplevel);
            }
            REQUIRE(connection.roundtrip(window));
            break;
        case 18:
            what = "dark";
            test.others_dark = !test.others_dark;
            break;
        default:
            what = "wait";
            REQUIRE(test.run(window, static_cast<int>(roll(130))));
        }
        if (!alive) {
            drop(chosen);
        }
        for (auto next = lockers.begin(); next != lockers.end();) {
            const auto locker = next++;
            if (!connection.roundtrip(locker->client)) {
                drop(locker);
            }
        }
        if (!check(what, may_unlock)) {
            std::fprintf(stderr, "seed %u step %d: %s\n", seed, step, trail.c_str());
            return false;
        }
    }
    // Whatever happened, a new lock screen must be able to end it.
    test.others_dark = true;
    while (!lockers.empty()) {
        drop(lockers.begin());
    }
    REQUIRE(test.run(window, 30));
    for (const bool right : {false, true}) {
        if (!present[right]) {
            auto &output = right ? test.right : test.left;
            if (!output) {
                output = fixture.output();
            }
            (void)part3_output_set_enabled(output.get(), true);
            REQUIRE(test.add(output.get(), right ? "right" : "left", right ? 160 : 0));
        }
        (void)part3_output_set_enabled(right ? test.right.get() : test.left.get(), true);
        fixture.scene.schedule_frame(
            part3_output_handle(right ? test.right.get() : test.left.get()));
    }
    LockScreen rescue;
    REQUIRE(rescue.connect(connection));
    rescue.request();
    if (!connection.wait(rescue.client, [&] { return rescue.locked == 1; })) {
        std::fprintf(stderr, "seed %u: locked out: %s\n", seed, trail.c_str());
        return false;
    }
    // It gets the keyboard, and the desktop gets it back afterwards.
    REQUIRE(rescue.cover(connection));
    REQUIRE(connection.wait(rescue.client, [&] { return rescue.has_keyboard(); }));
    for (const auto key : {KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_ENTER}) {
        seat.key(key);
    }
    REQUIRE(connection.wait(rescue.client, [&] { return rescue.released.size() == 6; }));
    REQUIRE(rescue.pressed.size() == 6);
    seat.click(60, 45);
    REQUIRE(connection.wait(rescue.client, [&] { return rescue.client.button_releases == 1; }));
    rescue.unlock();
    REQUIRE(connection.wait(
        window, [&] { return !test.lock->active() && window.keyboard_surface == window.surface; }));
    keys = window.keys;
    seat.key(KEY_A);
    REQUIRE(connection.wait(window, [&] { return window.keys == keys + 1; }));
    // Enough happened for this to mean something.
    REQUIRE(lock_count && recorded);
    return test.clean();
}

// An app drags something without offering data and opens a menu during the drag.
// wlroots stops Seaside if the drag is left over when the app closes.
bool run_lock_drag_and_menu(const Fixture &fixture) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    auto &seat = test.seat;
    Client app;
    WindowId id{};
    REQUIRE(test.map(app, id, 40, red, "app") && test.shows(app, 0, red));
    const auto drag_and_open_menu = [&](Client &client, WindowId window) {
        const auto geometry = test.desktop.windows().view(window).geometry;
        seat.x = geometry.x + 20;
        seat.y = geometry.y + 20;
        part3_input_relative(seat.devices.get(), 1, 0, 1, 0);
        client.button_serial = 0;
        part3_input_button(seat.devices.get(), BTN_LEFT, true);
        REQUIRE(connection.wait(client, [&] { return client.button_serial != 0; }));
        const std::unique_ptr<wl_data_device, decltype(&wl_data_device_release)> device{
            wl_data_device_manager_get_data_device(client.data_devices, client.seat),
            wl_data_device_release};
        wl_data_device_start_drag(device.get(), nullptr, client.surface, nullptr,
                                  client.button_serial);
        REQUIRE(connection.roundtrip(client) && part3_seat_has_drag(seat.input->seat()));
        Popup menu;
        (void)connection.open_popup(client, menu, nullptr, client.button_serial, 0, nullptr, blue);
        REQUIRE(part3_seat_has_drag(seat.input->seat()));
        return true;
    };
    // Letting go of the button ends the drag, and the next click arrives.
    REQUIRE(drag_and_open_menu(app, id) && connection.roundtrip(app));
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.roundtrip(app) && !part3_seat_has_drag(seat.input->seat()));
    const auto clicks = app.button_releases;
    seat.click(seat.x, seat.y);
    REQUIRE(connection.wait(app, [&] { return app.button_releases == clicks + 1; }));
    // So does closing the window, or losing the app.
    for (const bool crash : {false, true}) {
        Client brief;
        WindowId brief_id{};
        REQUIRE(test.map(brief, brief_id, 200, green, "brief"));
        REQUIRE(drag_and_open_menu(brief, brief_id));
        if (crash) {
            shutdown(wl_display_get_fd(brief.display), SHUT_RDWR);
        } else {
            brief.destroy_window();
            REQUIRE(connection.roundtrip(brief));
        }
        REQUIRE(connection.wait(app, [&] { return !part3_seat_has_drag(seat.input->seat()); }));
        part3_input_button(seat.devices.get(), BTN_LEFT, false);
    }

    REQUIRE(drag_and_open_menu(app, id) && connection.roundtrip(app));
    LockScreen screen;
    REQUIRE(test.lock_with(screen) && !part3_seat_has_drag(seat.input->seat()));
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    app.destroy_window();
    REQUIRE(connection.roundtrip(app) && test.lock->active());
    seat.click(60, 45);
    seat.key(KEY_ESC);
    REQUIRE(connection.wait(screen.client, [&] {
        return screen.client.button_releases == 1 && screen.released.size() == 1;
    }));
    return test.clean();
}

// The session ends while it is locked.
bool run_lock_teardown(const Fixture &fixture, int state) {
    LockTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, 40, red, "window") && test.shows(window, 0, red));
    LockScreen screen;
    REQUIRE(screen.connect(connection));
    if (state == 0) {
        test.others_dark = false;
        screen.request();
        REQUIRE(test.run(screen.client, 40));
    } else {
        REQUIRE(test.lock_with(screen));
        if (state == 2) {
            screen.kill();
            REQUIRE(connection.wait(window, [&] { return !test.lock->status().lock_screen; }));
        }
    }
    // As shut_down does: the lock's owner goes first and never unlocks.
    test.lock.reset();
    REQUIRE(connection.repaint_surface(window, 100, 60, green));
    REQUIRE(test.run(window, 150));
    seaside_scene_target hit{};
    REQUIRE(!fixture.scene.window_at(40, 45, hit) || hit.surface != nullptr);
    for (const auto &watch : test.watches) {
        REQUIRE(watch->leaks == 0);
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    auto config = seaside::default_config();
    config.window.tiling = false;
    auto tiled = config;
    tiled.window.tiling = true;
    auto plain = config;
    plain.window.border_width = 0;
    const std::map<std::string_view, std::function<bool()>> scenarios{
        {"unlock", [&] { return run_fixture(config, run_lock_and_unlock); }},
        {"confirmation", [&] { return run_fixture(config, run_lock_confirmation); }},
        {"hotplug", [&] { return run_fixture(config, run_lock_hotplug); }},
        {"crash", [&] { return run_fixture(config, run_lock_crash); }},
        {"second-lock", [&] { return run_fixture(config, run_second_lock); }},
        {"held-input", [&] { return run_fixture(config, run_lock_held_input); }},
        {"grabs", [&] { return run_fixture(config, run_lock_grabs); }},
        {"drag-and-menu", [&] { return run_fixture(config, run_lock_drag_and_menu); }},
        {"input-method", [&] { return run_fixture(config, run_lock_input_method); }},
        {"requests", [&] { return run_fixture(config, run_lock_requests); }},
        {"capture", [&] { return run_fixture(config, run_lock_capture); }},
        {"scanout", [&] { return run_fixture(plain, run_lock_scanout); }},
        {"overlays",
         [&] {
             return run_fixture(config, [&](const Fixture &fixture) {
                 return run_lock_overlays(fixture, config);
             });
         }},
        {"blur", [&] { return run_fixture(config, run_lock_blur); }},
        {"stuck-monitor", [&] { return run_fixture(config, run_lock_stuck_monitor); }},
        {"takeover", [&] { return run_fixture(config, run_lock_takeover); }},
        {"devices", [&] { return run_fixture(config, run_lock_devices); }},
        {"teardown",
         [&] {
             return std::ranges::all_of(std::array{0, 1, 2}, [&](int state) {
                 return run_fixture(config, [state](const Fixture &fixture) {
                     return run_lock_teardown(fixture, state);
                 });
             });
         }},
        {"random",
         [&] {
             return std::ranges::all_of(std::array{1U, 2U, 3U, 4U, 5U, 6U}, [&](unsigned seed) {
                 return run_fixture(seed % 2 ? tiled : config, [seed](const Fixture &fixture) {
                     return run_lock_random(fixture, seed, 250);
                 });
             });
         }},
    };
    const auto scenario = argc == 2 ? scenarios.find(argv[1]) : scenarios.end();
    if (scenario == scenarios.end()) {
        std::fputs("Name one session lock scenario\n", stderr);
        return EXIT_FAILURE;
    }
    return scenario->second() ? EXIT_SUCCESS : EXIT_FAILURE;
}
