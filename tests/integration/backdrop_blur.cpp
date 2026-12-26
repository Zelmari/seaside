// Blur behind real clients: windows with invisible edges, bars and menus.

#define SEASIDE_PART4_NO_MAIN
#include "part4.cpp" // NOLINT(bugprone-suspicious-include)

#include "background_effect.hpp"
#include "ext-background-effect-v1-client-protocol.h"
#include "wayland_listener.hpp"

#include <array>
#include <drm_fourcc.h>
#include <random>

extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>
}

namespace {

constexpr std::uint32_t half_black = 0x80000000;

using Paint = std::function<std::uint32_t(int x, int y)>;

Paint solid(std::uint32_t argb) {
    return [argb](int, int) { return argb; };
}

// Squares of 8 pixels. Whatever is not exactly black or white was blurred.
std::uint32_t checkers(int x, int y) {
    return (x / 8 + y / 8) % 2 ? 0xffffffff : 0xff000000;
}

// Fills a surface with premultiplied ARGB colours and commits it. If only a
// part of it changed, the damage says so.
bool paint_argb(Client &client, wl_surface *surface, int width, int height, const Paint &paint,
                const WindowRect *damage = nullptr) {
    const int stride = width * 4, length = stride * height;
    const seaside::StorageFd file(memfd_create("blur-client", MFD_CLOEXEC));
    if (file.get() < 0 || ftruncate(file.get(), length) != 0) {
        return false;
    }
    void *data =
        mmap(nullptr, static_cast<std::size_t>(length), PROT_WRITE, MAP_SHARED, file.get(), 0);
    if (data == MAP_FAILED) {
        return false;
    }
    auto *pixels = static_cast<std::uint32_t *>(data);
    for (int i = 0; i < width * height; ++i) {
        pixels[i] = paint(i % width, i / width);
    }
    munmap(data, static_cast<std::size_t>(length));
    auto *pool = wl_shm_create_pool(client.shm, file.get(), length);
    auto *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    wl_surface_attach(surface, buffer, 0, 0);
    const WindowRect changed = damage ? *damage : WindowRect{0, 0, width, height};
    wl_surface_damage_buffer(surface, changed.x, changed.y, changed.width, changed.height);
    wl_surface_commit(surface);
    wl_buffer_destroy(buffer);
    return true;
}

// The picture on an output, addressed like the desktop.
class Screen {
  public:
    explicit Screen(part3_output *output) : output_(part3_output_handle(output)) {
        listener_.connect(output_->events.commit, *this, on_commit);
    }
    ~Screen() { wl_list_remove(&listener_.listener.link); }
    Screen(const Screen &) = delete;
    Screen &operator=(const Screen &) = delete;

    wlr_output *output() const { return output_; }
    unsigned frames() const { return frames_; }
    const std::vector<std::uint32_t> &pixels() const { return pixels_; }
    int width() const { return size().first; }
    int height() const { return size().second; }

    std::uint32_t at(int x, int y) const {
        int width, height;
        wlr_output_transformed_resolution(output_, &width, &height);
        wlr_box box{static_cast<int>((x + 0.5) * output_->scale),
                    static_cast<int>((y + 0.5) * output_->scale), 1, 1};
        wlr_box_transform(&box, &box, wlr_output_transform_invert(output_->transform), width,
                          height);
        return pixels_.empty() ? 0 : pixels_[box.y * output_->width + box.x] & 0xffffff;
    }

    // True if the checkers are blurred inside the boxes and nowhere else.
    bool blurred_only_in(std::span<const WindowRect> boxes, bool print = false) const {
        // Scaling smooths the edges of the squares, so look at their centres.
        const int step = output_->scale == 1 ? 1 : 8;
        for (int y = step / 2; y < height(); y += step) {
            for (int x = step / 2; x < width(); x += step) {
                const auto pixel = at(x, y);
                const bool blurred = pixel != 0 && pixel != 0xffffff;
                const bool expected = std::ranges::any_of(boxes, [&](const WindowRect &box) {
                    return x >= box.x && y >= box.y && x < box.x + box.width &&
                           y < box.y + box.height;
                });
                if (pixels_.empty() || blurred != expected) {
                    if (print) {
                        std::fprintf(stderr, "Expected %s pixel at (%d, %d), got %06x\n",
                                     expected ? "a blurred" : "a sharp", x, y, pixel);
                    }
                    return false;
                }
            }
        }
        return true;
    }

  private:
    std::pair<int, int> size() const {
        int width, height;
        wlr_output_effective_resolution(output_, &width, &height);
        return {width, height};
    }

    static void on_commit(wl_listener *listener, void *data) noexcept {
        auto &screen = seaside::Listener<Screen>::from(listener);
        const auto &state = *static_cast<wlr_output_event_commit *>(data)->state;
        if (!(state.committed & WLR_OUTPUT_STATE_BUFFER) || !state.buffer) {
            return;
        }
        ++screen.frames_;
        const int width = state.buffer->width, height = state.buffer->height;
        screen.pixels_.assign(static_cast<std::size_t>(width) * height, 0);
        auto *client = wlr_client_buffer_get(state.buffer);
        auto *texture = client ? client->texture
                               : wlr_texture_from_buffer(screen.output_->renderer, state.buffer);
        wlr_texture_read_pixels_options options{};
        options.data = screen.pixels_.data();
        options.format = DRM_FORMAT_ARGB8888;
        options.stride = static_cast<std::uint32_t>(width) * 4;
        if (!texture || !wlr_texture_read_pixels(texture, &options)) {
            screen.pixels_.clear();
        }
        if (!client) {
            wlr_texture_destroy(texture);
        }
    }

    wlr_output *output_;
    seaside::Listener<Screen> listener_;
    std::vector<std::uint32_t> pixels_;
    unsigned frames_ = 0;
};

// True if a screen still shows the same. Otherwise tells where it doesn't.
// A graphics card may round the same pixel differently depending on how much is
// redrawn around it, so there each color can be off by one. Software is exact.
bool same_picture(const Screen &screen, const std::vector<std::uint32_t> &before,
                  const char *problem) {
    const auto &pixels = screen.pixels();
    REQUIRE(pixels.size() == before.size());
    const int allowed = wlr_renderer_is_pixman(screen.output()->renderer) ? 0 : 1;
    const auto same = [allowed](std::uint32_t a, std::uint32_t b) {
        for (int shift = 0; shift < 32; shift += 8) {
            if (std::abs(static_cast<int>(a >> shift & 0xff) -
                         static_cast<int>(b >> shift & 0xff)) > allowed) {
                return false;
            }
        }
        return true;
    };
    const auto at = std::ranges::mismatch(before, pixels, same).in1 - before.begin();
    if (at == std::ssize(pixels)) {
        return true;
    }
    const int width = screen.output()->width;
    std::fprintf(stderr, "%s at pixel %td,%td: %08x, not %08x\n", problem, at % width, at / width,
                 before[at], pixels[at]);
    return false;
}

// A client's side of ext_background_effect_v1.
struct Effects {
    wl_registry *registry = nullptr;
    ext_background_effect_manager_v1 *manager = nullptr;
    std::vector<std::uint32_t> capabilities;

    ~Effects() {
        if (manager) {
            ext_background_effect_manager_v1_destroy(manager);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
    }
    bool bind(Connection &connection, Client &client) {
        static constexpr ext_background_effect_manager_v1_listener manager_listener{
            .capabilities =
                [](void *data, ext_background_effect_manager_v1 *, std::uint32_t flags) {
                    static_cast<std::vector<std::uint32_t> *>(data)->push_back(flags);
                },
        };
        static constexpr wl_registry_listener registry_listener{
            .global =
                [](void *data, wl_registry *registry, std::uint32_t name, const char *interface,
                   std::uint32_t version) {
                    auto &effects = *static_cast<Effects *>(data);
                    if (interface == std::string_view("ext_background_effect_manager_v1")) {
                        effects.manager = static_cast<ext_background_effect_manager_v1 *>(
                            wl_registry_bind(registry, name,
                                             &ext_background_effect_manager_v1_interface, version));
                        ext_background_effect_manager_v1_add_listener(
                            effects.manager, &manager_listener, &effects.capabilities);
                    }
                },
            .global_remove = [](void *, wl_registry *, std::uint32_t) {},
        };
        registry = wl_display_get_registry(client.display);
        wl_registry_add_listener(registry, &registry_listener, this);
        return connection.roundtrip(client) && connection.roundtrip(client) && manager;
    }
};

void set_blur_region(Client &client, ext_background_effect_surface_v1 *effect,
                     std::initializer_list<WindowRect> boxes) {
    auto *region = wl_compositor_create_region(client.compositor);
    for (const auto &box : boxes) {
        wl_region_add(region, box.x, box.y, box.width, box.height);
    }
    ext_background_effect_surface_v1_set_blur_region(effect, region);
    wl_region_destroy(region);
}

// The compositor's side of a surface of the newest client.
wlr_surface *server_surface(const Fixture &fixture, wl_surface *surface) {
    auto *newest = wl_client_from_link(wl_display_get_client_list(fixture.display)->prev);
    auto *resource =
        wl_client_get_object(newest, wl_proxy_get_id(reinterpret_cast<wl_proxy *>(surface)));
    return resource ? wlr_surface_from_resource(resource) : nullptr;
}

// Empty when the surface asks for no blur or never set a region.
WindowRect blur_extents(const wlr_surface *surface) {
    const auto *region = seaside::background_blur_region(surface);
    if (!region) {
        return {};
    }
    const auto *box = pixman_region32_extents(region);
    return {box->x1, box->y1, box->x2 - box->x1, box->y2 - box->y1};
}

seaside_scene_window_placement placed(WindowRect box, std::uint64_t stacking) {
    seaside_scene_window_placement placement{};
    placement.geometry = {box.x, box.y, box.width, box.height};
    placement.output = placement.clip = {0, 0, 160, 90};
    placement.stacking = stacking;
    placement.border_width = 2;
    placement.visible = true;
    return placement;
}

WindowId newest_window(const Fixture &fixture) {
    WindowId newest = 0;
    for (const auto &[id, window] : fixture.desktop.windows().state().windows()) {
        newest = window.mapped ? std::max(newest, id) : newest;
    }
    return newest;
}

// Terminals such as foot put invisible strips around a window to resize it by.
bool run_invisible_edges(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output &&
            fixture.desktop.add_output(part3_output_handle(output.get()), "blur", output_bounds));
    fixture.scene.set_border_colors(blue, blue);
    fixture.scene.set_blur(true, 1, 2);
    Connection connection(fixture.display);
    Client lower, upper;
    REQUIRE(connection.connect(lower) && connection.open(lower));
    REQUIRE(connection.attach(lower, 46, 40, true, green));
    const auto lower_id = newest_window(fixture);

    REQUIRE(connection.connect(upper) && connection.open(upper));
    xdg_surface_ack_configure(upper.xdg, upper.serial);
    xdg_surface_set_window_geometry(upper.xdg, 0, 0, 40, 40);
    REQUIRE(paint_argb(upper, upper.surface, 40, 40, solid(half_black)));
    Subsurface edge;
    edge.surface = wl_compositor_create_surface(upper.compositor);
    edge.role = wl_subcompositor_get_subsurface(upper.subcompositor, edge.surface, upper.surface);
    wl_subsurface_set_position(edge.role, -5, 0);
    REQUIRE(paint_argb(upper, edge.surface, 5, 40, solid(0)));
    wl_surface_commit(upper.surface);
    REQUIRE(lower_id && connection.wait(upper, [&] { return newest_window(fixture) > lower_id; }));
    const auto upper_id = newest_window(fixture);

    // The lower window ends at 56 and its border at 58, where the border of
    // the upper window starts. The invisible strip reaches from 55 to 60.
    fixture.scene.place_window(lower_id, placed({10, 20, 46, 40}, 1));
    fixture.scene.place_window(upper_id, placed({60, 20, 40, 40}, 2));
    REQUIRE(connection.roundtrip(upper));
    REQUIRE(part3_output_sample_pixel(output.get(), 60, 40));
    REQUIRE(connection.wait(upper, [&] { // blurred green from the lower window
        const auto pixel = part3_output_get_pixel(output.get());
        return pixel.frames && (pixel.rgb & 0xff00) > 0;
    }));
    for (const unsigned x : {55u, 56u, 57u, 58u, 59u}) {
        REQUIRE(wait_pixel(connection, upper, output.get(), x, 40, x == 55 ? green : blue));
    }
    return true;
}

bool run_protocol(const Fixture &fixture) {
    auto effect = seaside::BackgroundEffect::create(fixture.display);
    REQUIRE(effect);
    Connection connection(fixture.display);
    Client client;
    Effects effects, second;
    REQUIRE(connection.connect(client) && effects.bind(connection, client));
    REQUIRE(effects.capabilities == std::vector<std::uint32_t>{0});
    effect->set_blur(true);
    effect->set_blur(true);
    REQUIRE(second.bind(connection, client));
    effect->set_blur(false);
    effect->set_blur(true);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((effects.capabilities == std::vector<std::uint32_t>{0, 1, 0, 1}));
    REQUIRE((second.capabilities == std::vector<std::uint32_t>{1, 0, 1}));

    // A region counts from the next commit, and stays until it is replaced.
    auto *parent = wl_compositor_create_surface(client.compositor);
    auto *blur = ext_background_effect_manager_v1_get_background_effect(effects.manager, parent);
    set_blur_region(client, blur, {{1, 2, 3, 4}});
    REQUIRE(connection.roundtrip(client));
    auto *server_parent = server_surface(fixture, parent);
    REQUIRE(server_parent && blur_extents(server_parent) == WindowRect{});
    wl_surface_commit(parent);
    wl_surface_commit(parent);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((blur_extents(server_parent) == WindowRect{1, 2, 3, 4}));
    set_blur_region(client, blur, {{-5, -5, 1000, 1000}, {2000, 0, 5, 5}});
    wl_surface_commit(parent);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((blur_extents(server_parent) == WindowRect{-5, -5, 2010, 1000}));
    ext_background_effect_surface_v1_set_blur_region(blur, nullptr);
    REQUIRE(connection.roundtrip(client) && blur_extents(server_parent) != WindowRect{});
    wl_surface_commit(parent);
    REQUIRE(connection.roundtrip(client) && blur_extents(server_parent) == WindowRect{});

    // Destroying the object removes the region with the next commit, and the
    // surface can get a new one before that.
    set_blur_region(client, blur, {{1, 1, 1, 1}});
    wl_surface_commit(parent);
    ext_background_effect_surface_v1_destroy(blur);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((blur_extents(server_parent) == WindowRect{1, 1, 1, 1}));
    blur = ext_background_effect_manager_v1_get_background_effect(second.manager, parent);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((blur_extents(server_parent) == WindowRect{1, 1, 1, 1}));
    wl_surface_commit(parent);
    REQUIRE(connection.roundtrip(client) && blur_extents(server_parent) == WindowRect{});

    // A synchronized subsurface changes together with its parent.
    auto *child = wl_compositor_create_surface(client.compositor);
    auto *role = wl_subcompositor_get_subsurface(client.subcompositor, child, parent);
    auto *child_blur =
        ext_background_effect_manager_v1_get_background_effect(second.manager, child);
    set_blur_region(client, child_blur, {{0, 0, 7, 7}});
    wl_surface_commit(child);
    REQUIRE(connection.roundtrip(client));
    auto *server_child = server_surface(fixture, child);
    REQUIRE(server_child && blur_extents(server_child) == WindowRect{});
    set_blur_region(client, child_blur, {{0, 0, 8, 8}}); // not committed
    wl_surface_commit(parent);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((blur_extents(server_child) == WindowRect{0, 0, 7, 7}));

    // Objects can outlive the manager, the server side and their surface.
    ext_background_effect_manager_v1_destroy(std::exchange(second.manager, nullptr));
    REQUIRE(connection.roundtrip(client));
    effect->set_blur(false);
    effect.reset();
    set_blur_region(client, child_blur, {{0, 0, 9, 9}});
    wl_surface_commit(child);
    wl_surface_commit(parent);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((blur_extents(server_child) == WindowRect{0, 0, 9, 9}));
    wl_subsurface_destroy(role);
    wl_surface_destroy(child);
    ext_background_effect_surface_v1_destroy(child_blur);
    REQUIRE(connection.roundtrip(client));
    ext_background_effect_surface_v1_destroy(blur);
    wl_surface_destroy(parent);
    return connection.roundtrip(client);
}

bool run_protocol_errors(const Fixture &fixture) {
    auto effect = seaside::BackgroundEffect::create(fixture.display);
    REQUIRE(effect);
    Connection connection(fixture.display);
    const auto expect_error = [&](Client &client, const wl_interface &interface,
                                  std::uint32_t code) {
        for (int i = 0; i < 1000 && !wl_display_get_error(client.display); ++i) {
            connection.pump(client);
        }
        const wl_interface *source = nullptr;
        const auto error = wl_display_get_protocol_error(client.display, &source, nullptr);
        return wl_display_get_error(client.display) == EPROTO && source &&
               source->name == std::string_view(interface.name) && error == code;
    };
    {
        Client client;
        Effects effects;
        REQUIRE(connection.connect(client) && effects.bind(connection, client));
        auto *surface = wl_compositor_create_surface(client.compositor);
        auto *first =
            ext_background_effect_manager_v1_get_background_effect(effects.manager, surface);
        auto *again =
            ext_background_effect_manager_v1_get_background_effect(effects.manager, surface);
        REQUIRE(expect_error(client, ext_background_effect_manager_v1_interface,
                             EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS));
        ext_background_effect_surface_v1_destroy(first);
        ext_background_effect_surface_v1_destroy(again);
        wl_surface_destroy(surface);
    }
    Client client;
    Effects effects;
    REQUIRE(connection.connect(client) && effects.bind(connection, client));
    auto *surface = wl_compositor_create_surface(client.compositor);
    auto *orphan = ext_background_effect_manager_v1_get_background_effect(effects.manager, surface);
    wl_surface_destroy(surface);
    REQUIRE(connection.roundtrip(client));
    ext_background_effect_surface_v1_set_blur_region(orphan, nullptr);
    REQUIRE(expect_error(client, ext_background_effect_surface_v1_interface,
                         EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED));
    ext_background_effect_surface_v1_destroy(orphan);
    return true;
}

// One client that shows checkers on every output and can put bars over them.
class Stage {
  public:
    explicit Stage(const Fixture &fixture) : fixture(fixture), connection(fixture.display) {}

    bool start(std::initializer_list<part3_output *> outputs) {
        effect = seaside::BackgroundEffect::create(fixture.display);
        fixture.scene.set_blur(true, 1, 2);
        int x = 0;
        for (auto *output : outputs) {
            auto &screen = screens.emplace_back(std::make_unique<Screen>(output));
            const WindowRect bounds{x, 0, screen->width(), screen->height()};
            REQUIRE(fixture.desktop.add_output(screen->output(),
                                               "blur-" + std::to_string(screens.size()), bounds));
            x += bounds.width;
        }
        REQUIRE(effect && connection.connect(client) && client.layers);
        REQUIRE(effects.bind(connection, client));
        for (std::size_t i = 0; i < screens.size(); ++i) {
            auto &backdrop = backdrops.emplace_back(std::make_unique<Layer>());
            backdrop->create(client, client.outputs[i], ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, all,
                             0, 0, -1);
            REQUIRE(show(*backdrop, checkers));
            REQUIRE(expect_blur(*screens[i], {}));
        }
        return true;
    }

    // A see-through layer surface.
    bool show(Layer &layer, const Paint &paint = solid(0)) {
        zwlr_layer_surface_v1_add_listener(layer.role, &layer_listener, &layer);
        wl_surface_commit(layer.surface);
        REQUIRE(connection.wait(client, [&] { return layer.serial != 0; }));
        zwlr_layer_surface_v1_ack_configure(layer.role, layer.serial);
        REQUIRE(paint_argb(client, layer.surface, layer.width, layer.height, paint));
        return connection.roundtrip(client);
    }

    bool show_bar(Layer &bar, int height, std::uint32_t level = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                  std::size_t output = 0) {
        bar.create(client, client.outputs[output], level,
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                       ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                   0, static_cast<std::uint32_t>(height), height);
        return show(bar);
    }

    ext_background_effect_surface_v1 *blur(wl_surface *surface,
                                           std::initializer_list<WindowRect> boxes) {
        auto *object =
            ext_background_effect_manager_v1_get_background_effect(effects.manager, surface);
        set_blur_region(client, object, boxes);
        wl_surface_commit(surface);
        return object;
    }

    bool expect_blur(const Screen &screen, std::initializer_list<WindowRect> boxes) {
        const std::span expected(boxes.begin(), boxes.size());
        return connection.wait(client, [&] { return screen.blurred_only_in(expected); }) ||
               screen.blurred_only_in(expected, true);
    }

    // True if no output draws a frame while the client and the server have
    // time to do so.
    bool idle() {
        const auto frames = [&] {
            unsigned count = 0;
            for (const auto &screen : screens) {
                count += screen->frames();
            }
            return count;
        };
        // What is already on its way may still arrive.
        for (int i = 0; i < 20; ++i) {
            REQUIRE(connection.pump(client));
        }
        const unsigned before = frames();
        for (int i = 0; i < 40; ++i) {
            REQUIRE(connection.pump(client));
        }
        return frames() == before;
    }

    static constexpr std::uint32_t all =
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;

    const Fixture &fixture;
    std::unique_ptr<seaside::BackgroundEffect> effect;
    std::vector<std::unique_ptr<Screen>> screens;
    Connection connection;
    Client client;
    Effects effects;
    std::vector<std::unique_ptr<Layer>> backdrops;
};

bool run_regions(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    auto &screen = *stage.screens[0];
    auto &client = stage.client;
    Layer bar;
    REQUIRE(stage.show_bar(bar, 24) && stage.expect_blur(screen, {}));

    // Changing the region alone is enough to redraw.
    auto *blur = stage.blur(bar.surface, {{8, 0, 40, 16}});
    REQUIRE(stage.expect_blur(screen, {{8, 0, 40, 16}}));
    set_blur_region(client, blur, {{3, 5, 10, 9}, {20, 1, 7, 30}, {24, 8, 50, 3}});
    REQUIRE(stage.connection.roundtrip(client) && stage.expect_blur(screen, {{8, 0, 40, 16}}));
    wl_surface_commit(bar.surface);
    REQUIRE(stage.expect_blur(screen, {{3, 5, 10, 9}, {20, 1, 7, 23}, {24, 8, 50, 3}}));
    set_blur_region(client, blur, {{-1000, -1000, 100000, 100000}});
    wl_surface_commit(bar.surface);
    REQUIRE(stage.expect_blur(screen, {{0, 0, 160, 24}}));
    set_blur_region(client, blur, {{INT_MIN, INT_MIN, INT_MAX, INT_MAX}, {0, 100, 160, 24}});
    wl_surface_commit(bar.surface);
    REQUIRE(stage.expect_blur(screen, {}));

    // The blur follows the bar.
    set_blur_region(client, blur, {{0, 0, 160, 24}});
    zwlr_layer_surface_v1_set_margin(bar.role, 13, 0, 0, 0);
    wl_surface_commit(bar.surface);
    REQUIRE(stage.expect_blur(screen, {{0, 13, 160, 24}}));

    // Destroying the object ends it, and so does unmapping the bar.
    ext_background_effect_surface_v1_destroy(blur);
    wl_surface_commit(bar.surface);
    REQUIRE(stage.expect_blur(screen, {}));
    blur = stage.blur(bar.surface, {{0, 0, 80, 8}});
    REQUIRE(stage.expect_blur(screen, {{0, 13, 80, 8}}));
    bar.destroy();
    REQUIRE(stage.expect_blur(screen, {}));
    ext_background_effect_surface_v1_destroy(blur);

    // A surface can be cut out of rounded corners, but not out of confetti.
    Layer panel;
    REQUIRE(stage.show_bar(panel, 90));
    blur = ext_background_effect_manager_v1_get_background_effect(stage.effects.manager,
                                                                  panel.surface);
    const auto ask = [&](int columns) {
        auto *region = wl_compositor_create_region(client.compositor);
        for (int y = 0; y < 90; ++y) {
            for (int x = 0; x < columns; ++x) {
                wl_region_add(region, 2 * x + y % 2, y, 1, 1);
            }
        }
        ext_background_effect_surface_v1_set_blur_region(blur, region);
        wl_region_destroy(region);
        wl_surface_commit(panel.surface);
    };
    ask(40);
    REQUIRE(stage.connection.wait(client, [&] {
        return screen.at(1, 1) != 0 && screen.at(78, 88) != 0xffffff && screen.at(0, 1) == 0;
    }));
    ask(60);
    return stage.expect_blur(screen, {});
}

// The image of the blur is smaller than the screen. Pieces that show only a
// fraction of one of its pixels must still follow what changes next to them.
bool run_thin_pieces(const Fixture &fixture, float scale, wl_output_transform transform) {
    auto output = fixture.output();
    REQUIRE(output && part3_output_set_scale(output.get(), scale) &&
            part3_output_set_transform(output.get(), transform));
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    auto &screen = *stage.screens[0];
    auto &client = stage.client;
    constexpr int height = 24;
    Layer bar, below;
    REQUIRE(stage.show_bar(bar, height));
    auto *blur = stage.blur(bar.surface, {{3, 0, 1, 24},
                                          {9, 2, 5, 3},
                                          {21, 5, 3, 17},
                                          {30, 7, 40, 1},
                                          {75, 1, 13, 5},
                                          {99, 11, 7, 9},
                                          {120, 0, 39, 23}});
    below.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
                 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 160, 16, -1);
    zwlr_layer_surface_v1_set_margin(below.role, height, 0, 0, 0);
    REQUIRE(stage.show(below, solid(0xff000000 | red)));
    for (const auto color : {green, blue, red}) {
        REQUIRE(paint_argb(client, below.surface, 160, 16, solid(0xff000000 | color)));
        REQUIRE(stage.connection.wait(client, [&] { return screen.at(40, 30) == color; }));
        REQUIRE(stage.idle());
        const auto shown = screen.pixels();
        const unsigned drawn = screen.frames();
        part3_output_damage_whole(output.get());
        REQUIRE(stage.connection.wait(client, [&] { return screen.frames() > drawn; }));
        REQUIRE(same_picture(screen, shown, "Old blur"));
    }
    ext_background_effect_surface_v1_destroy(blur);
    return true;
}

// At a fractional scale, surfaces end within a pixel. The pixels at their edges
// must follow every change, and must not get brighter with each.
bool run_edges(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output && part3_output_set_scale(output.get(), 1.5));
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    fixture.scene.set_blur(false, 1, 2);
    auto &screen = *stage.screens[0];
    auto &client = stage.client;
    constexpr std::uint32_t corner =
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;

    // The monitor cuts off ten rows. The last of them blends into the next one.
    Layer cut;
    cut.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, corner, 40, 40, -1);
    zwlr_layer_surface_v1_set_margin(cut.role, -10, 0, 0, 0);
    REQUIRE(stage.show(cut, solid(0xff000000 | red)));
    REQUIRE(stage.connection.wait(client, [&] { return screen.at(5, 0) == red; }));
    const WindowRect row{0, 9, 40, 1};
    const auto striped = [](int, int y) { return 0xff000000 | (y == 9 ? green : red); };
    REQUIRE(paint_argb(client, cut.surface, 40, 40, striped, &row));
    REQUIRE(stage.connection.wait(client, [&] { return screen.at(5, 0) != red; }));

    // A panel from pixel 70.5 to 87 is drawn from 71 on. Pixel 70 belongs to the
    // see-through surface below.
    auto &backdrop = *stage.backdrops[0];
    REQUIRE(
        paint_argb(client, backdrop.surface, backdrop.width, backdrop.height, solid(0x80008000)));
    Layer panel;
    panel.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, corner, 11, 40, -1);
    zwlr_layer_surface_v1_set_margin(panel.role, 8, 0, 0, 47);
    auto *opaque = wl_compositor_create_region(client.compositor);
    wl_region_add(opaque, 0, 0, 11, 40);
    wl_surface_set_opaque_region(panel.surface, opaque);
    wl_region_destroy(opaque);
    REQUIRE(stage.show(panel, solid(0xff000000 | blue)) && stage.idle());
    const auto beside = [&] { return screen.pixels()[30 * screen.output()->width + 70]; };
    REQUIRE((beside() & 0xffffff) == 0x008000);
    const auto shown = screen.pixels();
    for (int i = 0; i < 3; ++i) {
        const unsigned drawn = screen.frames();
        REQUIRE(paint_argb(client, panel.surface, 11, 40, solid(0xff000000 | blue)));
        REQUIRE(stage.connection.wait(client, [&] { return screen.frames() > drawn; }));
        REQUIRE(same_picture(screen, shown, "Drawn twice"));
    }
    return true;
}

bool run_transforms(const Fixture &fixture, float scale, wl_output_transform transform) {
    auto output = fixture.output();
    REQUIRE(output && part3_output_set_scale(output.get(), scale) &&
            part3_output_set_transform(output.get(), transform));
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    auto &screen = *stage.screens[0];
    Layer bar;
    REQUIRE(stage.show_bar(bar, 24));
    auto *blur = stage.blur(bar.surface, {{8, 8, 16, 8}, {40, 0, 24, 16}});
    REQUIRE(stage.expect_blur(screen, {{8, 8, 16, 8}, {40, 0, 24, 16}}));
    ext_background_effect_surface_v1_destroy(blur);
    return true;
}

// The newest window at the same place and size as its content.
bool place(Stage &stage, WindowId id, WindowRect box, bool fit = false) {
    auto placement = placed(box, id);
    placement.border_width = 0;
    placement.fit_resize_buffer = fit;
    stage.fixture.scene.place_window(id, placement);
    return stage.connection.roundtrip(stage.client);
}

bool run_moving_content(const Fixture &fixture) {
    auto output = fixture.output(), other = fixture.output();
    REQUIRE(output && other);
    Stage stage(fixture);
    REQUIRE(stage.start({output.get(), other.get()}));
    auto &screen = *stage.screens[0], &second = *stage.screens[1];
    auto &client = stage.client;
    auto &connection = stage.connection;
    Layer bar;
    REQUIRE(stage.show_bar(bar, 16));
    auto *blur = stage.blur(bar.surface, {{0, 0, 160, 16}});
    REQUIRE(stage.expect_blur(screen, {{0, 0, 160, 16}}) && stage.expect_blur(second, {}));

    // A window below the bar shows through it, wherever it goes and whatever
    // it draws.
    REQUIRE(connection.open(client) && connection.attach(client, 60, 60, true, red));
    const auto id = newest_window(fixture);
    const auto wait_color = [&](int x, int y, std::uint32_t color) {
        return connection.wait(client, [&] { return screen.at(x, y) == color; });
    };
    REQUIRE(id && place(stage, id, {0, 0, 60, 60}));
    REQUIRE(wait_color(2, 4, red) && screen.at(150, 4) != red);
    REQUIRE(place(stage, id, {100, 0, 60, 60}));
    REQUIRE(wait_color(157, 4, red) && screen.at(2, 4) != red);
    REQUIRE(connection.attach(client, 60, 60, false, green));
    REQUIRE(wait_color(157, 4, green) && wait_color(157, 40, green));

    // Fullscreen hides the bar and its blur. Leaving it brings both back.
    REQUIRE(fixture.desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, id));
    REQUIRE(connection.wait(client, [&] { return client.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(client, blue) && wait_color(80, 4, blue));
    REQUIRE(connection.wait(client, [&] {
        const char *reason = fixture.scene.render_status(screen.output()).fallback_reason;
        return !reason || !std::string_view(reason).contains("blur");
    }));
    REQUIRE(fixture.desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, id));
    client.destroy_window();
    REQUIRE(stage.expect_blur(screen, {{0, 0, 160, 16}}));

    // A menu blurs the bar and what is below that.
    Popup popup;
    REQUIRE(connection.open_popup(client, popup, &bar));
    auto *menu_blur = stage.blur(popup.surface, {{0, 0, 100, 100}});
    REQUIRE(paint_argb(client, popup.surface, 12, 8, solid(0)));
    REQUIRE(
        stage.expect_blur(screen, {{0, 0, 160, 16}, {popup.geometry.x, popup.geometry.y, 12, 8}}));
    ext_background_effect_surface_v1_destroy(menu_blur);
    wl_surface_commit(popup.surface);

    // Turning blur off in the config ends it everywhere until it is back.
    fixture.scene.set_blur(false, 1, 2);
    REQUIRE(stage.expect_blur(screen, {}));
    fixture.scene.set_blur(true, 1, 2);
    REQUIRE(stage.expect_blur(screen, {{0, 0, 160, 16}}));

    // One bar for each monitor, with an own region.
    Layer second_bar;
    REQUIRE(stage.show_bar(second_bar, 24, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, 1));
    auto *second_blur = stage.blur(second_bar.surface, {{40, 0, 80, 24}});
    REQUIRE(stage.expect_blur(second, {{40, 0, 80, 24}}));
    REQUIRE(stage.expect_blur(screen, {{0, 0, 160, 16}}));
    ext_background_effect_surface_v1_destroy(second_blur);
    ext_background_effect_surface_v1_destroy(blur);
    return true;
}

// A blurred popup above a fullscreen game, and a blurred bar that stays hidden
// there. The game is presented directly whenever nothing is above it.
bool run_over_fullscreen(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    auto &screen = *stage.screens[0];
    auto &client = stage.client;
    auto &connection = stage.connection;
    Layer bar;
    REQUIRE(stage.show_bar(bar, 16));
    auto *bar_blur = stage.blur(bar.surface, {{0, 0, 160, 16}});
    REQUIRE(connection.open(client) && connection.attach(client, 60, 60, true, red));
    REQUIRE(fixture.desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0,
                                     newest_window(fixture)));
    REQUIRE(connection.wait(client, [&] { return client.configured.fullscreen; }));
    const auto play = [&](const Paint &paint) {
        auto *opaque = wl_compositor_create_region(client.compositor);
        wl_region_add(opaque, 0, 0, 160, 90);
        wl_surface_set_opaque_region(client.surface, opaque);
        wl_region_destroy(opaque);
        return paint_argb(client, client.surface, 160, 90, paint);
    };
    const auto inverted = [](int x, int y) { return checkers(x + 8, y); };
    REQUIRE(connection.attach_configured(client, red) && play(checkers));
    part3_output_allow_scanout(output.get());
    const auto presented_as = [&](std::string_view mode) {
        return connection.wait(client, [&] {
            return fixture.scene.render_status(screen.output()).presentation_mode == mode;
        });
    };
    REQUIRE(presented_as("scanout"));

    for (const bool shown : {true, false, true}) {
        fixture.scene.set_overlays_over_fullscreen(shown);
        Layer popup;
        popup.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, 40, 24,
                     0);
        REQUIRE(stage.show(popup));
        auto *popup_blur = stage.blur(popup.surface, {{8, 0, 32, 24}});
        if (shown) {
            REQUIRE(presented_as("composed"));
            REQUIRE(stage.expect_blur(screen, {{128, 0, 32, 24}}));
            // It follows the game, and rests with it.
            for (const Paint &paint : {Paint(inverted), Paint(checkers)}) {
                const auto before = screen.at(140, 4);
                REQUIRE(play(paint));
                REQUIRE(connection.wait(client, [&] { return screen.at(140, 4) != before; }));
                REQUIRE(stage.expect_blur(screen, {{128, 0, 32, 24}}) && stage.idle());
            }
            // Hiding it is enough to end the blur, and showing it to return it.
            fixture.scene.set_overlays_over_fullscreen(false);
            REQUIRE(presented_as("scanout") && play(checkers) && presented_as("scanout"));
            fixture.scene.set_overlays_over_fullscreen(true);
            REQUIRE(presented_as("composed"));
            REQUIRE(stage.expect_blur(screen, {{128, 0, 32, 24}}));
        } else {
            REQUIRE(play(checkers) && connection.roundtrip(client) && presented_as("scanout"));
        }
        ext_background_effect_surface_v1_destroy(popup_blur);
        popup.destroy();
        REQUIRE(connection.roundtrip(client) && play(checkers) && presented_as("scanout"));
    }
    client.destroy_window();
    REQUIRE(stage.expect_blur(screen, {{0, 0, 160, 16}}));
    ext_background_effect_surface_v1_destroy(bar_blur);
    return true;
}

// Frames cost power, so only what shows through the blur may cause them.
bool run_idle(const Fixture &fixture) {
    auto output = fixture.output(), other = fixture.output();
    REQUIRE(output && other);
    Stage stage(fixture);
    REQUIRE(stage.start({output.get(), other.get()}));
    auto &screen = *stage.screens[0], &second = *stage.screens[1];
    auto &client = stage.client;
    Layer bar, hidden, cover;
    REQUIRE(stage.show_bar(bar, 16));
    auto *blur = stage.blur(bar.surface, {{0, 0, 80, 16}});
    REQUIRE(stage.expect_blur(screen, {{0, 0, 80, 16}}));
    REQUIRE(stage.idle());

    // Commits that show nothing new, here or on the other monitor.
    for (int i = 0; i < 5; ++i) {
        wl_surface_commit(bar.surface);
        wl_surface_commit(stage.backdrops[1]->surface);
        REQUIRE(stage.idle());
    }
    // The other monitor changes and this one rests.
    const unsigned before = screen.frames();
    for (const auto color : {red, green, blue}) {
        const unsigned drawn = second.frames();
        REQUIRE(
            paint_argb(client, stage.backdrops[1]->surface, 160, 90, solid(0xff000000 | color)));
        REQUIRE(stage.connection.wait(client, [&] { return second.frames() > drawn; }));
        REQUIRE(stage.idle() && screen.frames() == before);
    }

    // Something changes below an opaque panel. It is not visible itself, but
    // shines into the blur next to the panel.
    hidden.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
                  ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 40, 32, -1);
    REQUIRE(stage.show(hidden, solid(0xff000000 | red)));
    cover.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 40, 32, -1);
    auto *opaque = wl_compositor_create_region(client.compositor);
    wl_region_add(opaque, 0, 0, 40, 32);
    wl_surface_set_opaque_region(cover.surface, opaque);
    wl_region_destroy(opaque);
    REQUIRE(stage.show(cover, solid(0xff000000 | green)));
    const auto tint = [&] { return screen.at(42, 8); };
    REQUIRE(stage.connection.wait(
        client, [&] { return screen.at(8, 8) == green && (tint() >> 16) > (tint() & 0xff); }));
    REQUIRE(stage.idle());
    REQUIRE(paint_argb(client, hidden.surface, 40, 32, solid(0xff000000 | blue)));
    REQUIRE(stage.connection.wait(client, [&] { return (tint() >> 16) < (tint() & 0xff); }));
    REQUIRE(stage.idle());

    // A panel that appears there does the same.
    Layer late;
    late.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
                ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 40, 32, -1);
    REQUIRE(stage.show(late, solid(0xff000000 | red)));
    REQUIRE(stage.connection.wait(client, [&] { return (tint() >> 16) > (tint() & 0xff); }));
    REQUIRE(stage.idle());
    late.destroy();
    REQUIRE(stage.connection.wait(client, [&] { return (tint() >> 16) < (tint() & 0xff); }));
    REQUIRE(stage.idle());

    // The same after the monitor refused a frame and its repetition.
    part8_reject_next_frame(screen.output(), 2);
    REQUIRE(stage.idle() && screen.output()->needs_frame);
    REQUIRE(paint_argb(client, hidden.surface, 40, 32, solid(0xff000000 | red)));
    REQUIRE(stage.connection.wait(client, [&] { return (tint() >> 16) > (tint() & 0xff); }));
    REQUIRE(stage.idle() && !screen.output()->needs_frame);
    ext_background_effect_surface_v1_destroy(blur);
    return true;
}

// Needs a graphics card: apps that draw with it hand over a point in time at
// which their drawing is done, and get one back when the buffer is free.
bool run_explicit_sync(const Fixture &fixture) {
    const int fd = wlr_renderer_get_drm_fd(fixture.renderer);
    REQUIRE(fd >= 0 && fixture.renderer->features.timeline);
    REQUIRE(wlr_linux_drm_syncobj_manager_v1_create(fixture.display, 1, fd));
    auto output = fixture.output();
    REQUIRE(output);
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    auto &screen = *stage.screens[0];
    auto &client = stage.client;
    auto &connection = stage.connection;
    Layer bar;
    REQUIRE(client.sync_manager && stage.show_bar(bar, 16));
    auto *blur = stage.blur(bar.surface, {{0, 0, 160, 16}});
    REQUIRE(connection.open(client) && connection.attach(client, 100, 60, true, red));
    REQUIRE(place(stage, newest_window(fixture), {0, 0, 100, 60}));
    REQUIRE(connection.wait(client, [&] { return screen.at(4, 4) == red; }));

    const std::unique_ptr<wlr_drm_syncobj_timeline, decltype(&wlr_drm_syncobj_timeline_unref)>
        timeline(wlr_drm_syncobj_timeline_create(fd), wlr_drm_syncobj_timeline_unref);
    REQUIRE(timeline);
    const seaside::StorageFd exported(wlr_drm_syncobj_timeline_export(timeline.get()));
    REQUIRE(exported.get() >= 0);
    auto *points =
        wp_linux_drm_syncobj_manager_v1_import_timeline(client.sync_manager, exported.get());
    auto *sync = wp_linux_drm_syncobj_manager_v1_get_surface(client.sync_manager, client.surface);
    const auto released = [&](unsigned point) {
        bool ready = false;
        return wlr_drm_syncobj_timeline_check(timeline.get(), point,
                                              DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &ready) &&
               ready;
    };
    unsigned point = 0;
    for (const auto color : {green, blue, red, green}) {
        const unsigned acquire = ++point, release = ++point;
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync, points, 0, acquire);
        wp_linux_drm_syncobj_surface_v1_set_release_point(sync, points, 0, release);
        REQUIRE(connection.attach(client, 100, 60, false, color));
        REQUIRE(wlr_drm_syncobj_timeline_signal(timeline.get(), acquire));
        // Far enough from the edge of the window, its blur is as plain as it is.
        REQUIRE(connection.wait(client, [&] {
            return screen.at(4, 40) == color && screen.at(4, 4) == color &&
                   screen.at(98, 4) != color && screen.at(98, 4) != 0 &&
                   screen.at(98, 4) != 0xffffff;
        }));
        REQUIRE(!released(release) &&
                (release < 4 || connection.wait(client, [&] { return released(release - 2); })));
    }
    // The buffer stays on screen after its sync object is gone.
    wp_linux_drm_syncobj_surface_v1_destroy(sync);
    set_blur_region(client, blur, {{0, 0, 160, 8}});
    wl_surface_commit(bar.surface);
    REQUIRE(connection.wait(
        client, [&] { return screen.at(98, 12) == green && screen.at(98, 4) != green; }));
    wp_linux_drm_syncobj_timeline_v1_destroy(points);
    ext_background_effect_surface_v1_destroy(blur);
    return true;
}

bool run_window_regions(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    Stage stage(fixture);
    REQUIRE(stage.start({output.get()}));
    auto &screen = *stage.screens[0];
    auto &client = stage.client;
    REQUIRE(stage.connection.open(client));
    xdg_surface_ack_configure(client.xdg, client.serial);
    REQUIRE(paint_argb(client, client.surface, 40, 40, solid(0)) &&
            stage.connection.wait(client, [&] { return newest_window(fixture) != 0; }));
    const auto id = newest_window(fixture);
    REQUIRE(place(stage, id, {16, 24, 40, 40}));
    REQUIRE(stage.expect_blur(screen, {{16, 24, 40, 40}}));

    // A region replaces the blur a window gets by itself, and follows its
    // surface when that is scaled.
    auto *blur = stage.blur(client.surface, {{0, 0, 10, 20}, {30, 30, 100, 100}});
    REQUIRE(stage.expect_blur(screen, {{16, 24, 10, 20}, {46, 54, 10, 10}}));
    REQUIRE(place(stage, id, {16, 8, 80, 60}, true));
    REQUIRE(stage.expect_blur(screen, {{16, 8, 20, 30}, {76, 53, 20, 15}}));

    // It can also ask for no blur at all, or for blur where nothing is.
    const auto choose = [&](std::initializer_list<WindowRect> boxes) {
        set_blur_region(client, blur, boxes);
        wl_surface_commit(client.surface);
    };
    choose({});
    REQUIRE(stage.expect_blur(screen, {}) && stage.idle());
    ext_background_effect_surface_v1_set_blur_region(blur, nullptr);
    wl_surface_commit(client.surface);
    REQUIRE(stage.expect_blur(screen, {{16, 8, 80, 60}}));
    choose({{100, 100, 5, 5}});
    REQUIRE(stage.expect_blur(screen, {}));
    choose({{0, 0, 10, 40}});
    REQUIRE(place(stage, id, {-8, 24, 40, 40}) && stage.expect_blur(screen, {{0, 24, 2, 40}}));
    REQUIRE(place(stage, id, {-16, 24, 40, 40}) && stage.expect_blur(screen, {}));
    ext_background_effect_surface_v1_destroy(blur);
    wl_surface_commit(client.surface);
    REQUIRE(stage.expect_blur(screen, {{0, 24, 24, 40}}));

    // The choice of a subsurface counts for the window.
    Subsurface child;
    child.surface = wl_compositor_create_surface(client.compositor);
    child.role =
        wl_subcompositor_get_subsurface(client.subcompositor, child.surface, client.surface);
    auto *child_blur = stage.blur(child.surface, {});
    REQUIRE(paint_argb(client, child.surface, 8, 8, solid(0)));
    wl_surface_commit(client.surface);
    REQUIRE(stage.expect_blur(screen, {}));
    ext_background_effect_surface_v1_destroy(child_blur);
    wl_surface_commit(child.surface);
    wl_surface_commit(client.surface);
    REQUIRE(stage.expect_blur(screen, {{0, 24, 24, 40}}));
    return true;
}

// Changes bars, windows and menus at random. What the monitors show must equal
// a complete repaint each time, and stay the same with a blur made from scratch.
class RandomDesktop {
  public:
    RandomDesktop(const Fixture &fixture, unsigned seed)
        : random_(seed), outputs_{fixture.output(refresh), fixture.output(refresh)},
          stage_(fixture) {}
    ~RandomDesktop() {
        for (const auto &output : outputs_) {
            stage_.fixture.desktop.remove_output(part3_output_handle(output.get()));
        }
    }
    RandomDesktop(const RandomDesktop &) = delete;
    RandomDesktop &operator=(const RandomDesktop &) = delete;

    bool run() {
        REQUIRE(outputs_[0] && outputs_[1]);
        if (chance(60)) {
            constexpr float scales[]{1, 1.25f, 1.5f, 2};
            const float scale = scales[pick(0, 3)];
            const auto transform = static_cast<wl_output_transform>(pick(0, 7));
            REQUIRE(part3_output_set_scale(outputs_[0].get(), scale) &&
                    part3_output_set_transform(outputs_[0].get(), transform));
        }
        REQUIRE(stage_.start({outputs_[0].get(), outputs_[1].get()}));
        for (std::size_t i = 0; i < backdrops_.size(); ++i) {
            const auto &layer = *stage_.backdrops[i];
            backdrops_[i] = {layer.width, layer.height, checkers, false};
        }
        auto &scene = stage_.fixture.scene;
        for (int round = 0; round < 25; ++round) {
            const double strength = pick(1, 10) / 10.0;
            const int passes = pick(1, 3);
            scene.set_blur(true, strength, passes);
            for (int steps = pick(1, 4); steps > 0; --steps) {
                REQUIRE(change_something());
            }
            REQUIRE(settle());
            const auto shown = pictures();
            for (const auto &output : outputs_) {
                part3_output_damage_whole(output.get());
            }
            REQUIRE(settle() && still_shows(shown, "Old picture"));
            scene.set_blur(false, strength, passes);
            REQUIRE(settle());
            scene.set_blur(true, strength, passes);
            REQUIRE(settle() && still_shows(shown, "Old blur"));
        }
        return true;
    }

  private:
    static constexpr int refresh = 1'000'000; // a frame each millisecond

    struct Picture {
        int width = 0, height = 0;
        Paint paint;
        bool opaque = false;
    };
    struct Blur {
        Blur() = default;
        ~Blur() { reset(); }
        Blur(const Blur &) = delete;
        Blur &operator=(const Blur &) = delete;
        void reset() {
            if (object) {
                ext_background_effect_surface_v1_destroy(std::exchange(object, nullptr));
            }
        }
        ext_background_effect_surface_v1 *object = nullptr;
    };
    struct Bar {
        Layer layer;
        Subsurface child;
        Blur blur;
        Picture picture;
    };
    struct Window {
        Client client;
        Effects effects;
        Blur blur;
        std::unique_ptr<Popup> menu;
        Picture picture;
        WindowId id = 0;
        std::uint64_t stacking = 0;
    };

    // Independent of the compiler, unlike the distributions of the library.
    int pick(int low, int high) {
        return low + static_cast<int>(random_() % static_cast<unsigned>(high - low + 1));
    }
    bool chance(int percent) { return pick(1, 100) <= percent; }
    template <class Items> auto *any(Items &items) {
        return items.empty() ? nullptr : items[pick(0, static_cast<int>(items.size()) - 1)].get();
    }

    bool draw(Client &client, wl_surface *surface, Picture &picture) {
        const std::uint32_t color = 0xff000000 | (random_() & 0xffffff);
        const int look = pick(0, 4), shift = pick(0, 7);
        const Paint paints[]{
            solid(0),
            solid(half_black),
            solid(color),
            [shift](int x, int y) { return checkers(x + shift, y); },
            [color](int x, int y) { return (x / 7 + y / 5) % 3 ? 0u : color; },
        };
        Paint paint = paints[look];
        bool opaque = look == 2 || look == 3;
        WindowRect part{0, 0, picture.width, picture.height};
        if (picture.paint && chance(50)) {
            part = {pick(0, picture.width - 1), pick(0, picture.height - 1), pick(1, picture.width),
                    pick(1, picture.height)};
            opaque = opaque && picture.opaque;
            paint = [part, paint, old = picture.paint](int x, int y) {
                const bool inside = x >= part.x && y >= part.y && x < part.x + part.width &&
                                    y < part.y + part.height;
                return inside ? paint(x, y) : old(x, y);
            };
        }
        picture.paint = paint;
        picture.opaque = opaque;
        auto *region = wl_compositor_create_region(client.compositor);
        if (opaque && chance(70)) {
            const bool whole = chance(70);
            wl_region_add(region, 0, 0, picture.width, whole ? picture.height : 10);
        }
        wl_surface_set_opaque_region(surface, region);
        wl_region_destroy(region);
        return paint_argb(client, surface, picture.width, picture.height, paint, &part);
    }

    void choose_blur(Client &client, Effects &effects, Blur &blur, wl_surface *surface,
                     const Picture &size) {
        if (!blur.object) {
            blur.object =
                ext_background_effect_manager_v1_get_background_effect(effects.manager, surface);
        } else if (chance(20)) {
            blur.reset();
            return;
        }
        auto *region = wl_compositor_create_region(client.compositor);
        for (int boxes = pick(0, 6); boxes > 0; --boxes) {
            const WindowRect box{pick(-10, size.width), pick(-10, size.height),
                                 pick(1, size.width + 5), pick(1, size.height + 5)};
            wl_region_add(region, box.x, box.y, box.width, box.height);
            const WindowRect hole{pick(0, size.width), pick(0, size.height), pick(1, 20),
                                  pick(1, 20)};
            if (chance(30)) {
                wl_region_subtract(region, hole.x, hole.y, hole.width, hole.height);
            }
        }
        ext_background_effect_surface_v1_set_blur_region(blur.object,
                                                         chance(90) ? region : nullptr);
        wl_region_destroy(region);
    }

    void move_bar(const Bar &bar) {
        const WindowRect margin{pick(-10, 40), pick(-10, 40), pick(-10, 40), pick(-10, 40)};
        zwlr_layer_surface_v1_set_margin(bar.layer.role, margin.x, margin.y, margin.width,
                                         margin.height);
    }

    bool add_bar() {
        auto &bar = *bars_.emplace_back(std::make_unique<Bar>());
        auto &client = stage_.client;
        auto *output = client.outputs[chance(75) ? 0 : 1];
        const auto level = static_cast<std::uint32_t>(pick(0, 3));
        const auto anchor = static_cast<std::uint32_t>(pick(0, 15));
        bar.picture.width = pick(8, stage_.screens[0]->width());
        bar.picture.height = pick(4, 50);
        bar.layer.create(client, output, level, anchor, bar.picture.width, bar.picture.height,
                         chance(80) ? -1 : 0);
        move_bar(bar);
        if (chance(70)) {
            choose_blur(client, stage_.effects, bar.blur, bar.layer.surface, bar.picture);
        }
        zwlr_layer_surface_v1_add_listener(bar.layer.role, &layer_listener, &bar.layer);
        wl_surface_commit(bar.layer.surface);
        REQUIRE(stage_.connection.wait(client, [&] { return bar.layer.serial != 0; }));
        zwlr_layer_surface_v1_ack_configure(bar.layer.role, bar.layer.serial);
        return draw(client, bar.layer.surface, bar.picture);
    }

    bool change_child(Bar &bar) {
        auto &client = stage_.client;
        auto &child = bar.child;
        if (!child.surface) {
            child.surface = wl_compositor_create_surface(client.compositor);
            child.role = wl_subcompositor_get_subsurface(client.subcompositor, child.surface,
                                                         bar.layer.surface);
            if (chance(50)) {
                wl_subsurface_set_desync(child.role);
            }
        }
        const int x = pick(-10, 40), y = pick(-10, 20);
        wl_subsurface_set_position(child.role, x, y);
        if (chance(30)) {
            wl_subsurface_place_below(child.role, bar.layer.surface);
        }
        Picture picture{pick(4, 60), pick(4, 30), {}, false};
        REQUIRE(draw(client, child.surface, picture));
        if (chance(80)) {
            wl_surface_commit(bar.layer.surface);
        }
        return true;
    }

    bool add_window() {
        const auto &fixture = stage_.fixture;
        auto &connection = stage_.connection;
        const auto before = newest_window(fixture);
        auto &window = *windows_.emplace_back(std::make_unique<Window>());
        auto &client = window.client;
        REQUIRE(connection.connect(client) && window.effects.bind(connection, client) &&
                connection.open(client));
        xdg_surface_ack_configure(client.xdg, client.serial);
        window.picture.width = pick(20, 100);
        window.picture.height = pick(20, 80);
        REQUIRE(draw(client, client.surface, window.picture));
        REQUIRE(connection.wait(client, [&] { return newest_window(fixture) != before; }));
        window.id = newest_window(fixture);
        window.stacking = ++stacking_;
        return true;
    }

    void place(Window &window) {
        const int width = stage_.screens[0]->width(), height = stage_.screens[0]->height();
        if (chance(40)) {
            window.stacking = ++stacking_;
        }
        WindowRect box{pick(-20, width), pick(-20, height), window.picture.width,
                       window.picture.height};
        const bool stretched = chance(20);
        if (stretched) {
            box.width = pick(20, 100);
            box.height = pick(20, 80);
        }
        auto placement = placed(box, window.stacking);
        placement.output = placement.clip = {0, 0, width, height};
        if (chance(30)) {
            placement.clip = {pick(0, width / 2), pick(0, height / 2), pick(1, width),
                              pick(1, height)};
        }
        placement.fit_resize_buffer = stretched;
        placement.border_width = pick(0, 2);
        placement.visible = chance(90);
        stage_.fixture.scene.place_window(window.id, placement);
    }

    bool toggle_menu(Window &window) {
        if (window.menu) {
            window.menu.reset();
            return true;
        }
        window.menu = std::make_unique<Popup>();
        const int x = pick(0, 15);
        const std::uint32_t color = random_() & 0xffffff;
        // Seaside may dismiss it right away.
        (void)stage_.connection.open_popup(window.client, *window.menu, nullptr, 0, x, nullptr,
                                           color);
        return true;
    }

    bool change_something() {
        auto &client = stage_.client;
        auto *bar = any(bars_);
        auto *window = any(windows_);
        const int change = pick(0, 16);
        if (change <= 1) {
            return bars_.size() >= 6 || add_bar();
        }
        if (change <= 7) {
            if (!bar) {
                return true;
            }
            switch (change) {
            case 2:
                choose_blur(client, stage_.effects, bar->blur, bar->layer.surface, bar->picture);
                wl_surface_commit(bar->layer.surface);
                return true;
            case 3:
                move_bar(*bar);
                wl_surface_commit(bar->layer.surface);
                return true;
            case 4:
                return change_child(*bar);
            case 5:
                if (chance(60)) {
                    std::erase_if(bars_, [&](const auto &entry) { return entry.get() == bar; });
                }
                return true;
            default:
                return draw(client, bar->layer.surface, bar->picture);
            }
        }
        if (change == 8) {
            return windows_.size() >= 3 || add_window();
        }
        if (change == 9) {
            const int output = pick(0, 1);
            return draw(client, stage_.backdrops[output]->surface, backdrops_[output]);
        }
        if (!window) {
            return true;
        }
        switch (change) {
        case 10:
            choose_blur(window->client, window->effects, window->blur, window->client.surface,
                        window->picture);
            wl_surface_commit(window->client.surface);
            return true;
        case 11:
            return toggle_menu(*window);
        case 12:
            if (chance(50)) {
                window->menu.reset();
                window->blur.reset();
                window->client.destroy_window();
                REQUIRE(stage_.connection.roundtrip(window->client));
                std::erase_if(windows_, [&](const auto &entry) { return entry.get() == window; });
            }
            return true;
        case 13:
        case 14:
            place(*window);
            return true;
        default:
            return draw(window->client, window->client.surface, window->picture);
        }
    }

    // Waits until everything the clients sent is on the monitors.
    bool settle() {
        for (int i = 0; i < 3; ++i) {
            for (const auto &window : windows_) {
                REQUIRE(stage_.connection.roundtrip(window->client));
            }
            REQUIRE(stage_.connection.roundtrip(stage_.client));
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (int calm = 0; calm < 3;) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            REQUIRE(stage_.connection.pump(stage_.client));
            const bool busy = std::ranges::any_of(stage_.screens, [](const auto &screen) {
                return screen->output()->needs_frame || screen->output()->frame_pending;
            });
            calm = busy ? 0 : calm + 1;
        }
        return true;
    }

    std::vector<std::vector<std::uint32_t>> pictures() const {
        std::vector<std::vector<std::uint32_t>> copies;
        for (const auto &screen : stage_.screens) {
            copies.push_back(screen->pixels());
        }
        return copies;
    }

    bool still_shows(const std::vector<std::vector<std::uint32_t>> &shown,
                     const char *problem) const {
        for (std::size_t i = 0; i < shown.size(); ++i) {
            REQUIRE(same_picture(*stage_.screens[i], shown[i], problem));
        }
        return true;
    }

    std::mt19937 random_;
    std::array<Output, 2> outputs_;
    Stage stage_;
    std::array<Picture, 2> backdrops_;
    std::vector<std::unique_ptr<Bar>> bars_;
    std::vector<std::unique_ptr<Window>> windows_;
    std::uint64_t stacking_ = 10;
};

// Prints how long a frame takes on a big monitor while a window below a bar
// keeps changing: without blur, with a plain region and with rounded corners.
bool run_cost(const Fixture &fixture) {
    constexpr int width = 2560, height = 1440, bar_height = 40, frame_count = 300;
    wlr_output *output = wlr_headless_add_output(fixture.backend, width, height);
    REQUIRE(output && wlr_output_init_render(output, fixture.allocator, fixture.renderer));
    wlr_output_state enable;
    wlr_output_state_init(&enable);
    wlr_output_state_set_enabled(&enable, true);
    wlr_output_state_set_custom_mode(&enable, width, height, 1'000'000);
    const bool enabled = wlr_output_commit_state(output, &enable);
    wlr_output_state_finish(&enable);
    REQUIRE(enabled && fixture.desktop.add_output(output, "big", {0, 0, width, height}));
    fixture.scene.set_blur(true, 1, 2);

    using Clock = std::chrono::steady_clock;
    struct Timer {
        Clock::time_point start;
        std::vector<double> frames;
        seaside::Listener<Timer> commit;
    } timer;
    fixture.scene.set_before_frame(
        [](void *data, wlr_output *) noexcept { static_cast<Timer *>(data)->start = Clock::now(); },
        &timer);
    timer.commit.connect(output->events.commit, timer, [](wl_listener *listener, void *) noexcept {
        auto &timer = seaside::Listener<Timer>::from(listener);
        timer.frames.push_back(
            std::chrono::duration<double, std::micro>(Clock::now() - timer.start).count());
    });

    Stage stage(fixture);
    REQUIRE(stage.start({}));
    auto &client = stage.client;
    Layer bar;
    REQUIRE(stage.show_bar(bar, bar_height));
    REQUIRE(stage.connection.open(client) && stage.connection.attach(client, 1200, 800, true, red));
    const auto id = newest_window(fixture);
    auto placement = placed({600, 0, 1200, 800}, id);
    placement.output = placement.clip = {0, 0, width, height};
    fixture.scene.place_window(id, placement);
    auto *blur =
        ext_background_effect_manager_v1_get_background_effect(stage.effects.manager, bar.surface);
    const auto measure = [&](const char *name) {
        wl_surface_commit(bar.surface);
        REQUIRE(stage.connection.roundtrip(client));
        timer.frames.clear();
        for (int i = 0; timer.frames.size() < frame_count; ++i) {
            const auto count = timer.frames.size();
            REQUIRE(paint_argb(client, client.surface, 1200, 800, solid(0xff000000 | i * 77777)));
            REQUIRE(stage.connection.wait(client, [&] { return timer.frames.size() > count; }));
        }
        std::ranges::sort(timer.frames);
        std::printf("%-28s median %6.0f us, 95%% below %6.0f us\n", name,
                    timer.frames[frame_count / 2], timer.frames[frame_count * 95 / 100]);
        return true;
    };
    REQUIRE(measure("bar without blur"));
    set_blur_region(client, blur, {{0, 0, width, bar_height}});
    REQUIRE(measure("blurred bar"));
    auto *rounded = wl_compositor_create_region(client.compositor);
    for (int button = 0; button < 40; ++button) {
        for (int y = 0; y < 32; ++y) {
            const int inset = std::abs(y - 16) / 2;
            wl_region_add(rounded, button * 64 + inset, y + 4, 60 - 2 * inset, 1);
        }
    }
    ext_background_effect_surface_v1_set_blur_region(blur, rounded);
    wl_region_destroy(rounded);
    REQUIRE(measure("bar with 40 rounded buttons"));
    ext_background_effect_surface_v1_destroy(blur);
    wl_list_remove(&timer.commit.listener.link);
    fixture.scene.set_before_frame(nullptr, nullptr);
    fixture.desktop.remove_output(output);
    return true;
}

} // namespace

// Draws with the graphics card if a render node such as /dev/dri/renderD128
// follows the name of the scenario.
#ifndef SEASIDE_BLUR_NO_MAIN
int main(int argc, char **argv) {
    const std::string_view scenario = argc > 1 ? argv[1] : "";
    const char *render_node = argc > 2 ? argv[2] : nullptr;
    auto config = seaside::default_config();
    config.window.tiling = false;
    const auto run = [&](auto test) {
        return run_fixture(config, test, false, SceneSetup::server_first, render_node);
    };
    const std::map<std::string_view, std::function<bool()>> scenarios{
        {"windows", [&] { return run(run_invisible_edges); }},
        {"protocol", [&] { return run(run_protocol) && run(run_protocol_errors); }},
        {"regions", [&] { return run(run_regions); }},
        {"content", [&] { return run(run_moving_content); }},
        {"over-fullscreen", [&] { return run(run_over_fullscreen); }},
        {"window-regions", [&] { return run(run_window_regions); }},
        {"edges", [&] { return run(run_edges); }},
        {"idle", [&] { return run(run_idle); }},
        {"random",
         [&] {
             const char *chosen = std::getenv("SEASIDE_TEST_SEED");
             const std::vector<unsigned> seeds =
                 chosen ? std::vector<unsigned>{static_cast<unsigned>(std::atoi(chosen))}
                        : std::vector<unsigned>{6, 15, 59, 73, 167};
             return std::ranges::all_of(seeds, [&](unsigned seed) {
                 const bool passed = run(
                     [&](const Fixture &fixture) { return RandomDesktop(fixture, seed).run(); });
                 if (!passed) {
                     std::fprintf(stderr, "Failed with SEASIDE_TEST_SEED=%u\n", seed);
                 }
                 return passed;
             });
         }},
        {"explicit-sync", [&] { return run(run_explicit_sync); }},
        {"cost", [&] { return run(run_cost); }},
        {"transforms",
         [&] {
             constexpr std::pair<float, wl_output_transform> modes[]{
                 {1, WL_OUTPUT_TRANSFORM_NORMAL},      {1, WL_OUTPUT_TRANSFORM_90},
                 {1, WL_OUTPUT_TRANSFORM_FLIPPED_270}, {2, WL_OUTPUT_TRANSFORM_NORMAL},
                 {1.25, WL_OUTPUT_TRANSFORM_NORMAL},   {1.25, WL_OUTPUT_TRANSFORM_270},
                 {1.5, WL_OUTPUT_TRANSFORM_FLIPPED},
             };
             return std::ranges::all_of(modes, [&](const auto &mode) {
                 std::fprintf(stderr, "Scale %.2f, transform %d\n", mode.first, mode.second);
                 return run([&](const Fixture &fixture) {
                            return run_transforms(fixture, mode.first, mode.second);
                        }) &&
                        run([&](const Fixture &fixture) {
                            return run_thin_pieces(fixture, mode.first, mode.second);
                        });
             });
         }},
    };
    const auto found = scenarios.find(scenario);
    if (found == scenarios.end()) {
        std::fprintf(stderr, "Unknown blur scenario\n");
        return EXIT_FAILURE;
    }
    return found->second() ? EXIT_SUCCESS : EXIT_FAILURE;
}
#endif
