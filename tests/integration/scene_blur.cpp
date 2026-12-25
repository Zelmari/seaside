#include "scene_blur.hpp"
#include "wlr_scene_compat.hpp"
#include "wlroots_bridge.hpp"

#include <algorithm>
#include <array>
#include <drm_fourcc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "Scene blur at line %d: %s\n", __LINE__, #condition);                  \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

enum { WIDTH = 160, HEIGHT = 90, GLASS_WIDTH = 80, GLASS_HEIGHT = 50 };

// Only direct calls from Seaside/the fixture are wrapped, not wlroots'
// internal output swapchain operations.
static int allocations, reads;
static wlr_surface *explicit_surface;
static wlr_surface *retained_surface;
static uint32_t retained_sequence;
static wlr_drm_syncobj_timeline timeline;
extern "C" {
wlr_linux_drm_syncobj_surface_v1_state *__real_seaside_wlr_attachment_sync(wlr_surface *);
wlr_linux_drm_syncobj_surface_v1_state *__wrap_seaside_wlr_attachment_sync(wlr_surface *surface) {
    // The projection-sync fixture exercises real retained protocol attachments.
    // Supply one attachment here to check the blur decision independently.
    static wlr_linux_drm_syncobj_surface_v1_state retained{};
    retained.acquire_timeline = &timeline;
    return surface == retained_surface && surface->current.seq == retained_sequence
               ? &retained
               : __real_seaside_wlr_attachment_sync(surface);
}
wlr_linux_drm_syncobj_surface_v1_state *
__real_wlr_linux_drm_syncobj_v1_get_surface_state(wlr_surface *);
wlr_linux_drm_syncobj_surface_v1_state *
__wrap_wlr_linux_drm_syncobj_v1_get_surface_state(wlr_surface *surface) {
    static wlr_linux_drm_syncobj_surface_v1_state state{};
    state.acquire_timeline = &timeline;
    return surface == explicit_surface ? &state
                                       : __real_wlr_linux_drm_syncobj_v1_get_surface_state(surface);
}
wlr_buffer *__real_wlr_allocator_create_buffer(wlr_allocator *, int, int, const wlr_drm_format *);
wlr_buffer *__wrap_wlr_allocator_create_buffer(wlr_allocator *allocator, int width, int height,
                                               const wlr_drm_format *format) {
    ++allocations;
    return __real_wlr_allocator_create_buffer(allocator, width, height, format);
}
bool __real_wlr_texture_read_pixels(wlr_texture *, const wlr_texture_read_pixels_options *);
bool __wrap_wlr_texture_read_pixels(wlr_texture *texture,
                                    const wlr_texture_read_pixels_options *opts) {
    ++reads;
    return __real_wlr_texture_read_pixels(texture, opts);
}
}

struct lower_client {
    wl_display *client{}, *server{};
    wl_registry *registry{};
    wl_compositor *compositor{};
    wl_shm *shm{};
    wl_surface *surface{};
    wlr_scene_buffer *node{};
    static constexpr int size = 24;

    static void global(void *data, wl_registry *registry, uint32_t name, const char *iface,
                       uint32_t version) {
        auto *self = static_cast<lower_client *>(data);
        if (strcmp(iface, "wl_compositor") == 0) {
            self->compositor = static_cast<wl_compositor *>(
                wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (strcmp(iface, "wl_shm") == 0) {
            self->shm =
                static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
        }
    }

    void dispatch() {
        CHECK(wl_display_flush(client) >= 0);
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 0) == 0);
        wl_display_flush_clients(server);
    }

    void init(wl_display *display, wlr_renderer *renderer, wlr_scene_tree *tree) {
        server = display;
        // Install the product's surface replacement tracker. No real GPU
        // timeline or explicitly synchronized render pass is needed here.
        renderer->features.timeline = true;
        CHECK(seaside_wlr_compositor_create(display, renderer));
        renderer->features.timeline = false;
        CHECK(wlr_renderer_init_wl_shm(renderer, display));
        int sockets[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
        auto *peer = wl_client_create(server, sockets[0]);
        client = wl_display_connect_to_fd(sockets[1]);
        CHECK(client && peer);
        registry = wl_display_get_registry(client);
        static const wl_registry_listener listener{global, [](void *, wl_registry *, uint32_t) {}};
        CHECK(wl_registry_add_listener(registry, &listener, this) == 0);
        dispatch();
        CHECK(wl_display_dispatch(client) >= 0 && compositor && shm);
        surface = wl_compositor_create_surface(compositor);
        paint(0xffff0000);
        auto id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(surface));
        auto *resource = wl_client_get_object(peer, id);
        CHECK(resource);
        auto *scene_surface = wlr_scene_surface_create(tree, wlr_surface_from_resource(resource));
        CHECK(scene_surface);
        node = scene_surface->buffer;
    }

    void paint(uint32_t color) {
        const int fd = memfd_create("blur-source", MFD_CLOEXEC);
        const size_t bytes = size * size * sizeof(uint32_t);
        CHECK(fd >= 0 && ftruncate(fd, bytes) == 0);
        auto *pixels = static_cast<uint32_t *>(
            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        CHECK(pixels != MAP_FAILED);
        std::fill_n(pixels, size * size, color);
        munmap(pixels, bytes);
        auto *pool = wl_shm_create_pool(shm, fd, bytes);
        auto *buffer =
            wl_shm_pool_create_buffer(pool, 0, size, size, size * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, size, size);
        wl_surface_commit(surface);
        wl_buffer_destroy(buffer);
        dispatch();
    }

    void finish() {
        wl_surface_destroy(surface);
        wl_shm_destroy(shm);
        wl_compositor_destroy(compositor);
        wl_registry_destroy(registry);
        dispatch();
        wl_display_disconnect(client);
        wl_display_destroy_clients(server);
    }
};

struct glass {
    struct wlr_buffer base;
    uint32_t pixels[GLASS_WIDTH * GLASS_HEIGHT];
};
static_assert(std::is_standard_layout_v<glass>);

static void destroy_glass(struct wlr_buffer *buffer) noexcept {
    struct glass *glass = wl_container_of(buffer, glass, base);
    wlr_buffer_finish(buffer);
    free(glass);
}

static bool glass_data(struct wlr_buffer *buffer, uint32_t flags, void **data, uint32_t *format,
                       size_t *stride) noexcept {
    if (flags != WLR_BUFFER_DATA_PTR_ACCESS_READ) {
        return false;
    }
    struct glass *glass = wl_container_of(buffer, glass, base);
    *data = glass->pixels;
    *format = DRM_FORMAT_ARGB8888;
    *stride = GLASS_WIDTH * sizeof(*glass->pixels);
    return true;
}

static void glass_data_end(struct wlr_buffer *buffer) noexcept {
    (void)buffer;
}

static const struct wlr_buffer_impl glass_impl = {
    .destroy = destroy_glass,
    .get_dmabuf = nullptr,
    .get_shm = nullptr,
    .begin_data_ptr_access = glass_data,
    .end_data_ptr_access = glass_data_end,
};

static struct glass *create_glass(void) {
    struct glass *glass = static_cast<struct glass *>(calloc(1, sizeof(struct glass)));
    CHECK(glass);
    wlr_buffer_init(&glass->base, &glass_impl, GLASS_WIDTH, GLASS_HEIGHT);
    for (size_t i = 0; i < GLASS_WIDTH * GLASS_HEIGHT; ++i) {
        glass->pixels[i] = i < 10 * GLASS_WIDTH ? UINT32_C(0xff00ff00) : UINT32_C(0x80000000);
    }
    return glass;
}

static void read_output(struct wlr_scene_output *viewport, uint32_t pixels[WIDTH * HEIGHT]) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    CHECK(wlr_scene_output_build_state(viewport, &state, nullptr));
    CHECK(state.buffer && state.buffer->width == WIDTH && state.buffer->height == HEIGHT);
    struct wlr_texture *texture = wlr_texture_from_buffer(viewport->output->renderer, state.buffer);
    wlr_texture_read_pixels_options options{};
    options.data = pixels;
    options.format = DRM_FORMAT_XRGB8888;
    options.stride = WIDTH * sizeof(*pixels);
    CHECK(texture && wlr_texture_read_pixels(texture, &options));
    wlr_texture_destroy(texture);
    CHECK(wlr_output_commit_state(viewport->output, &state));
    wlr_output_state_finish(&state);
}

static uint32_t rgb(const uint32_t pixels[WIDTH * HEIGHT], int x, int y) {
    return pixels[y * WIDTH + x] & UINT32_C(0xffffff);
}

static bool update_blur(seaside_scene_blur **blur, wlr_scene_tree *stack, wlr_scene_tree *window,
                        wlr_scene_tree *content, wlr_output *output, const wlr_box &geometry,
                        double strength) {
    pixman_region32_t everywhere;
    pixman_region32_init_rect(&everywhere, geometry.x, geometry.y, geometry.width, geometry.height);
    const bool applied = seaside_scene_blur_update(blur, stack, window, content, &everywhere,
                                                   output, &geometry, strength, 2);
    pixman_region32_fini(&everywhere);
    return applied;
}

static void expect_update(seaside_scene_blur **blur, wlr_scene_tree *stack, wlr_scene_tree *window,
                          wlr_scene_tree *content, wlr_output *output, const wlr_box &geometry,
                          bool miss) {
    const auto before_alloc = allocations, before_read = reads;
    CHECK(update_blur(blur, stack, window, content, output, geometry, 1));
    CHECK(allocations - before_alloc == (miss ? 1 : 0));
    CHECK(reads - before_read == (miss ? 1 : 0));
}

int main(void) {
    struct wl_display *display = wl_display_create();
    CHECK(display);
    struct wlr_backend *backend = wlr_headless_backend_create(wl_display_get_event_loop(display));
    struct wlr_renderer *renderer = wlr_pixman_renderer_create();
    CHECK(backend && renderer);
    struct wlr_allocator *allocator = wlr_allocator_autocreate(backend, renderer);
    struct wlr_output *output = wlr_headless_add_output(backend, WIDTH, HEIGHT);
    CHECK(allocator && output && wlr_backend_start(backend));
    CHECK(wlr_output_init_render(output, allocator, renderer));
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    CHECK(wlr_output_commit_state(output, &state));
    wlr_output_state_finish(&state);

    struct wlr_scene *scene = wlr_scene_create();
    CHECK(scene);
    struct wlr_scene_output *viewport = wlr_scene_output_create(scene, output);
    CHECK(viewport);
    const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1}, green[4] = {0, 1, 0, 1};
    struct wlr_scene_rect *left = wlr_scene_rect_create(&scene->tree, WIDTH / 2, HEIGHT, red);
    struct wlr_scene_rect *right = wlr_scene_rect_create(&scene->tree, WIDTH / 2, HEIGHT, blue);
    CHECK(left && right);
    wlr_scene_node_set_position(&right->node, WIDTH / 2, 0);
    lower_client lower;
    lower.init(display, renderer, &scene->tree);
    wlr_scene_node_set_position(&lower.node->node, 16, 40);

    struct wlr_scene_tree *window = wlr_scene_tree_create(&scene->tree);
    CHECK(window);
    struct wlr_scene_tree *content = wlr_scene_tree_create(window);
    CHECK(content);
    wlr_scene_node_set_position(&window->node, 40, 20);
    struct glass *glass = create_glass();
    struct wlr_scene_buffer *surface = wlr_scene_buffer_create(content, &glass->base);
    CHECK(surface);
    pixman_region32_t opaque;
    pixman_region32_init_rect(&opaque, 0, 0, GLASS_WIDTH, 10);
    wlr_scene_buffer_set_opaque_region(surface, &opaque);
    pixman_region32_fini(&opaque);

    struct seaside_scene_blur *blur = nullptr;
    const struct wlr_box geometry = {0, 0, WIDTH, HEIGHT};
    uint32_t pixels[WIDTH * HEIGHT];
    auto update = [&](bool miss) {
        expect_update(&blur, &scene->tree, window, content, output, geometry, miss);
    };
    read_output(viewport, pixels);
    const uint32_t sharp = rgb(pixels, 76, 50);
    CHECK((sharp & 0xff) == 0);
    update(true);
    read_output(viewport, pixels);
    CHECK((rgb(pixels, 76, 50) & 0xff) > 20);
    CHECK(rgb(pixels, 76, 24) == UINT32_C(0x00ff00));
    CHECK(rgb(pixels, 76, 80) == UINT32_C(0xff0000));
    CHECK(!wlr_scene_output_needs_frame(viewport));
    update(false);
    CHECK(!wlr_scene_output_needs_frame(viewport));

    // The contributing SHM surface is entirely outside the glass and hidden
    // by an opaque foreground rect, but inside its filter's padded sample.
    auto *mask = wlr_scene_rect_create(&scene->tree, 24, 24, green);
    CHECK(mask);
    wlr_scene_node_set_position(&mask->node, 16, 40);
    update(false);
    read_output(viewport, pixels);
    const auto red_halo = rgb(pixels, 40, 52);
    wl_surface_commit(lower.surface); // nonvisual commit on a sampled lower surface
    lower.dispatch();
    update(false);
    lower.paint(0xff0000ff);
    update(true);
    read_output(viewport, pixels);
    CHECK(rgb(pixels, 40, 52) != red_halo && rgb(pixels, 30, 52) == 0x00ff00);
    std::array<uint32_t, WIDTH * HEIGHT> cached;
    std::copy_n(pixels, cached.size(), cached.begin());
    seaside_scene_blur_destroy(&blur);
    update(true);
    read_output(viewport, pixels);
    CHECK(std::equal(cached.begin(), cached.end(), pixels));

    // Enter and leave the sample without changing the lower surface's pixels.
    wlr_scene_node_set_position(&lower.node->node, -50, 40);
    update(true);
    read_output(viewport, pixels);
    CHECK(rgb(pixels, 40, 52) == red_halo);
    wlr_scene_node_set_position(&lower.node->node, 16, 40);
    update(true);
    // The scene node no longer carries a wait point. Both a live explicit
    // surface and the retained buffer after its sync object disappears must
    // retire the patch rather than sampling the source again.
    explicit_surface = wlr_scene_surface_try_from_buffer(lower.node)->surface;
    auto expect_decline = [&] {
        const int before_alloc = allocations, before_read = reads;
        CHECK(!update_blur(&blur, &scene->tree, window, content, output, geometry, 1));
        CHECK(allocations == before_alloc && reads == before_read);
    };
    expect_decline();
    lower.paint(0xff0000ff);
    retained_surface = explicit_surface;
    retained_sequence = explicit_surface->current.seq;
    explicit_surface = nullptr;
    expect_decline();
    lower.paint(0xff00ff00);
    update(true);
    lower.finish();
    update(true);
    wlr_scene_node_destroy(&mask->node);

    struct wlr_scene_rect *cover =
        wlr_scene_rect_create(&scene->tree, GLASS_WIDTH, GLASS_HEIGHT, green);
    CHECK(cover);
    wlr_scene_node_set_position(&cover->node, 40, 20);
    CHECK(!update_blur(&blur, &scene->tree, window, content, output, geometry, 1));
    read_output(viewport, pixels);
    CHECK(rgb(pixels, 76, 50) == UINT32_C(0x00ff00));
    wlr_scene_node_destroy(&cover->node);

    wlr_scene_rect_set_color(left, green);
    CHECK(update_blur(&blur, &scene->tree, window, content, output, geometry, 1));
    read_output(viewport, pixels);
    const uint32_t refreshed = rgb(pixels, 76, 50);
    CHECK((refreshed & UINT32_C(0xff0000)) == 0 && (refreshed & 0xff) > 20);
    wlr_scene_node_set_position(&window->node, 80, 20);
    CHECK(update_blur(&blur, &scene->tree, window, content, output, geometry, 1));
    read_output(viewport, pixels);
    CHECK(rgb(pixels, 76, 50) == UINT32_C(0x00ff00));
    wlr_scene_node_set_position(&window->node, 40, 20);
    CHECK(!update_blur(&blur, &scene->tree, window, content, output, geometry, 0));
    read_output(viewport, pixels);
    CHECK((rgb(pixels, 76, 50) & 0xff) == 0);

    // A second glass window samples both the first patch and its content.
    // Untracked raw sources always miss, even with unchanged addresses.
    auto *upper = wlr_scene_tree_create(&scene->tree);
    auto *upper_content = wlr_scene_tree_create(upper);
    CHECK(upper && upper_content && wlr_scene_buffer_create(upper_content, &glass->base));
    wlr_scene_node_set_position(&upper->node, 42, 24);
    seaside_scene_blur *upper_blur = nullptr;
    auto update_upper = [&](bool miss) {
        expect_update(&upper_blur, &scene->tree, upper, upper_content, output, geometry, miss);
    };
    update(true);
    update_upper(true);
    update_upper(true);
    seaside_scene_blur_mark_image(surface, true);
    update_upper(true);
    update_upper(false);
    wlr_scene_rect_set_color(right, red);
    update(true);
    update_upper(true);
    read_output(viewport, pixels);
    std::copy_n(pixels, cached.size(), cached.begin());
    seaside_scene_blur_destroy(&upper_blur);
    seaside_scene_blur_destroy(&blur);
    update(true);
    update_upper(true);
    read_output(viewport, pixels);
    CHECK(std::equal(cached.begin(), cached.end(), pixels));
    seaside_scene_blur_destroy(&upper_blur);
    wlr_scene_node_destroy(&upper->node);

    // One window straddles adjacent outputs: damage to the second sample
    // must neither invalidate nor replace the first output's patch.
    auto *second = wlr_headless_add_output(backend, WIDTH, HEIGHT);
    CHECK(second && wlr_output_init_render(second, allocator, renderer));
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    CHECK(wlr_output_commit_state(second, &state));
    wlr_output_state_finish(&state);
    auto *second_viewport = wlr_scene_output_create(scene, second);
    CHECK(second_viewport);
    wlr_scene_output_set_position(second_viewport, WIDTH, 0);
    wlr_scene_node_set_position(&window->node, WIDTH - 40, 20);
    wlr_box second_geometry{WIDTH, 0, WIDTH, HEIGHT};
    auto update_second = [&](bool miss) {
        expect_update(&blur, &scene->tree, window, content, second, second_geometry, miss);
    };
    update(true);
    update_second(true);
    update(false);
    update_second(false);
    auto *second_bg = wlr_scene_rect_create(&scene->tree, WIDTH, HEIGHT, blue);
    CHECK(second_bg);
    wlr_scene_node_set_position(&second_bg->node, WIDTH, 0);
    wlr_scene_node_lower_to_bottom(&second_bg->node);
    update(false);
    update_second(true);
    read_output(second_viewport, pixels);
    CHECK((rgb(pixels, 16, 50) & 0xff) > 0);
    auto *replacement = wlr_pixman_renderer_create();
    CHECK(replacement && wlr_output_init_render(second, allocator, replacement));
    update_second(true);
    update_second(false);
    CHECK(wlr_output_init_render(second, allocator, renderer));
    wlr_renderer_destroy(replacement);
    update_second(true);
    seaside_scene_blur_remove_output(blur, second);
    update(false);

    seaside_scene_blur_destroy(&blur);
    wlr_scene_node_destroy(&scene->tree.node);
    wlr_buffer_drop(&glass->base);
    wlr_backend_destroy(backend);
    wlr_allocator_destroy(allocator);
    wlr_renderer_destroy(renderer);
    wl_display_destroy(display);
    return 0;
}
