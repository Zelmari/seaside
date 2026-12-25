// Blur behind real clients: windows with invisible edges, bars and menus.

#define SEASIDE_PART4_NO_MAIN
#include "part4.cpp" // NOLINT(bugprone-suspicious-include)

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

} // namespace

int main(int argc, char **argv) {
    const std::string_view scenario = argc > 1 ? argv[1] : "";
    auto config = seaside::default_config();
    config.window.tiling = false;
    if (scenario == "windows") {
        return run_fixture(config, run_invisible_edges) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    std::fprintf(stderr, "Unknown blur scenario\n");
    return EXIT_FAILURE;
}
