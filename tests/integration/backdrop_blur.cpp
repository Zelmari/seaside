// Blur behind real clients: windows with invisible edges, bars and menus.

#define SEASIDE_PART4_NO_MAIN
#include "part4.cpp" // NOLINT(bugprone-suspicious-include)

#include "background_effect.hpp"
#include "ext-background-effect-v1-client-protocol.h"

namespace {

constexpr std::uint32_t half_black = 0x80000000;

// Fills a surface with one premultiplied ARGB colour and commits it.
bool paint_argb(Client &client, wl_surface *surface, int width, int height, std::uint32_t argb) {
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
    std::fill_n(static_cast<std::uint32_t *>(data), width * height, argb);
    munmap(data, static_cast<std::size_t>(length));
    auto *pool = wl_shm_create_pool(client.shm, file.get(), length);
    auto *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    wl_buffer_destroy(buffer);
    return true;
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

// Empty when the surface asks for no blur.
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
    REQUIRE(paint_argb(upper, upper.surface, 40, 40, half_black));
    Subsurface edge;
    edge.surface = wl_compositor_create_surface(upper.compositor);
    edge.role = wl_subcompositor_get_subsurface(upper.subcompositor, edge.surface, upper.surface);
    wl_subsurface_set_position(edge.role, -5, 0);
    REQUIRE(paint_argb(upper, edge.surface, 5, 40, 0));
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

} // namespace

int main(int argc, char **argv) {
    const std::string_view scenario = argc > 1 ? argv[1] : "";
    auto config = seaside::default_config();
    config.window.tiling = false;
    if (scenario == "windows") {
        return run_fixture(config, run_invisible_edges) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (scenario == "protocol") {
        return run_fixture(config, run_protocol) && run_fixture(config, run_protocol_errors)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    std::fprintf(stderr, "Unknown blur scenario\n");
    return EXIT_FAILURE;
}
