#include "scene_blur.hpp"
#include "layer_scene.hpp"
#include "scene_blur_gles.hpp"
#include "wlr_compat.hpp"
#include "wlr_scene_compat.hpp"
#include "wlroots_bridge.hpp"

#include <atomic>
#include <drm_fourcc.h>
#include <math.h>
#include <memory>
#include <new>
#include <stdlib.h>
#include <string.h>
#include <type_traits>
#include <vector>

extern "C" {
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>

// Exported, but missing from the public headers.
struct wlr_client_buffer *wlr_client_buffer_create(struct wlr_buffer *buffer,
                                                   struct wlr_renderer *renderer);
}

static_assert(std::is_standard_layout_v<wlr_scene_node>);

enum { BLUR_DOWNSAMPLE = 4, BLUR_MAX_DIMENSION = 1024, BLUR_MAX_PASSES = 4 };
// Every rectangle of a region is one more thing to draw. Rounded corners take
// one for each row, so this leaves room for a menu full of rounded buttons.
constexpr int max_blur_rects = 4096;

struct blur_image {
    struct wlr_buffer buffer;
    std::vector<uint32_t> pixels;
};
static_assert(std::is_standard_layout_v<blur_image>);

static bool operator==(const wlr_box &a, const wlr_box &b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static bool operator==(const wlr_fbox &a, const wlr_fbox &b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static bool operator==(const wlr_render_color &a, const wlr_render_color &b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

// Exact description of a draw into the downsampled target. Versions identify
// pixel contents independently of reusable node, wl_buffer or texture addresses.
struct blur_draw {
    uint64_t version;
    wlr_box dest;
    wlr_fbox source;
    wlr_render_color color;
    float opacity;
    wl_output_transform transform;
    wlr_scale_filter_mode filter;
    wlr_color_transfer_function transfer;
    wlr_color_named_primaries primaries;
    wlr_color_encoding encoding;
    wlr_color_range range;

    bool operator==(const blur_draw &) const = default;
};

struct blur_item {
    blur_draw draw;
    wlr_scene_buffer *buffer;
    wlr_texture *texture;
    // Set if the client's own drawing has to finish first.
    wlr_drm_syncobj_timeline *wait_timeline;
    uint64_t wait_point;
    std::unique_ptr<wlr_texture, decltype(&wlr_texture_destroy)> owned_texture{nullptr,
                                                                               wlr_texture_destroy};
};

struct blur_patch {
    struct wl_list link;
    struct wlr_output *output;
    struct wlr_renderer *renderer;
    struct wl_listener renderer_destroy;
    struct wlr_scene_tree *tree;
    struct blur_image *image;
    pixman_region32_t region;
    struct wlr_box sample;
    int radius, passes;
    std::vector<blur_item> items;
};
static_assert(std::is_standard_layout_v<blur_patch>);

struct seaside_scene_blur {
    struct wl_list patches;
};
static_assert(std::is_standard_layout_v<seaside_scene_blur>);

struct blur_pass {
    struct wlr_renderer *renderer;
    const struct wlr_scene_node *stop;
    const struct wlr_box *sample;
    double scale_x, scale_y;
    // What the last pass drew, replaced by what this one draws.
    std::vector<blur_item> &items;
    // Only compares, and leaves the items alone.
    bool compare = false;
    bool unchanged = true;
    size_t count = 0;
    bool failed = false;
};

struct content_stamp {
    wlr_addon addon;
    wl_listener commit;
    uint64_t version;
};

static uint64_t next_version() {
    static std::atomic_uint64_t version{0};
    return version.fetch_add(1, std::memory_order_relaxed) + 1;
}

static void destroy_stamp(wlr_addon *addon) noexcept {
    content_stamp *stamp = wl_container_of(addon, stamp, addon);
    wl_list_remove(&stamp->commit.link);
    wlr_addon_finish(addon);
    delete stamp;
}

static const wlr_addon_interface stamp_impl = {"seaside-blur-content", destroy_stamp};

static content_stamp *content_stamp_for(wlr_addon_set *set, bool create) {
    wlr_addon *addon = wlr_addon_find(set, &stamp_impl, &stamp_impl);
    content_stamp *stamp = nullptr;
    if (addon) {
        return wl_container_of(addon, stamp, addon);
    }
    if (create && (stamp = new (std::nothrow) content_stamp{})) {
        wl_list_init(&stamp->commit.link);
        wlr_addon_init(&stamp->addon, set, &stamp_impl, &stamp_impl);
    }
    return stamp;
}

void seaside_scene_blur_mark_image(wlr_scene_buffer *node, bool immutable) {
    if (content_stamp *stamp = content_stamp_for(&node->node.addons, immutable)) {
        stamp->version = immutable ? next_version() : 0;
    }
}

static void sampled_surface_commit(wl_listener *listener, void *data) noexcept {
    content_stamp *stamp = wl_container_of(listener, stamp, commit);
    const auto *surface = static_cast<wlr_surface *>(data);
    if ((surface->current.committed & WLR_SURFACE_STATE_BUFFER) ||
        pixman_region32_not_empty(&surface->buffer_damage)) {
        stamp->version = next_version();
    }
}

static uint64_t content_version(wlr_scene_buffer *node, wlr_surface *surface) {
    if (surface) {
        content_stamp *stamp = content_stamp_for(&surface->addons, true);
        if (stamp && !stamp->commit.notify) {
            stamp->version = next_version();
            stamp->commit.notify = sampled_surface_commit;
            wl_signal_add(&surface->events.commit, &stamp->commit);
        }
        return stamp ? stamp->version : 0;
    }
    const content_stamp *stamp = content_stamp_for(&node->node.addons, false);
    return stamp ? stamp->version : 0;
}

static void destroy_image(struct wlr_buffer *buffer) noexcept {
    struct blur_image *image = wl_container_of(buffer, image, buffer);
    wlr_buffer_finish(buffer);
    delete image;
}

static bool image_data(struct wlr_buffer *buffer, uint32_t flags, void **data, uint32_t *format,
                       size_t *stride) noexcept {
    if (flags != WLR_BUFFER_DATA_PTR_ACCESS_READ) {
        return false;
    }
    struct blur_image *image = wl_container_of(buffer, image, buffer);
    *data = image->pixels.data();
    // Do not advertise opacity. Damage to a covered source must still schedule
    // a frame when the overlying backdrop samples it.
    *format = DRM_FORMAT_ARGB8888;
    *stride = (size_t)buffer->width * sizeof(uint32_t);
    return true;
}

static void image_data_end(struct wlr_buffer *buffer) noexcept {
    (void)buffer;
}

static const struct wlr_buffer_impl image_impl = {
    .destroy = destroy_image,
    .get_dmabuf = nullptr,
    .get_shm = nullptr,
    .begin_data_ptr_access = image_data,
    .end_data_ptr_access = image_data_end,
};

static struct blur_image *new_image(int width, int height) {
    const size_t count = (size_t)width * height;
    try {
        auto image = std::make_unique<blur_image>();
        image->pixels.resize(count);
        wlr_buffer_init(&image->buffer, &image_impl, width, height);
        return image.release();
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
}

static void destroy_patch(struct blur_patch *patch) {
    wl_list_remove(&patch->link);
    wl_list_remove(&patch->renderer_destroy.link);
    wlr_scene_node_destroy(&patch->tree->node);
    wlr_buffer_unlock(&patch->image->buffer);
    pixman_region32_fini(&patch->region);
    delete patch;
}

static void patch_renderer_destroy(wl_listener *listener, void *) noexcept {
    blur_patch *patch = wl_container_of(listener, patch, renderer_destroy);
    patch->renderer = nullptr;
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
}

void seaside_scene_blur_remove_output(struct seaside_scene_blur *blur, struct wlr_output *output) {
    if (blur) {
        struct blur_patch *patch, *next;
        wl_list_for_each_safe(patch, next, &blur->patches, link) {
            if (patch->output == output) {
                destroy_patch(patch);
            }
        }
    }
}

void seaside_scene_blur_destroy(struct seaside_scene_blur **blur) {
    if (*blur) {
        struct blur_patch *patch, *next;
        wl_list_for_each_safe(patch, next, &(*blur)->patches, link) {
            destroy_patch(patch);
        }
        free(*blur);
        *blur = nullptr;
    }
}

struct blur_host_addon {
    wlr_addon addon;
    seaside_blur_host host;
};
static_assert(std::is_standard_layout_v<blur_host_addon>);

static void destroy_host(wlr_addon *addon) noexcept {
    blur_host_addon *owner = wl_container_of(addon, owner, addon);
    seaside_scene_blur_destroy(&owner->host.blur);
    wlr_addon_finish(addon);
    delete owner;
}

static const wlr_addon_interface host_impl = {"seaside-blur-host", destroy_host};

seaside_blur_host *seaside_blur_host_add(wlr_scene_tree *tree, wlr_scene_tree *content,
                                         void *window) {
    auto *owner = new (std::nothrow) blur_host_addon{};
    if (!owner) {
        return nullptr;
    }
    owner->host = {.content = content, .window = window, .blur = nullptr};
    wlr_addon_init(&owner->addon, &tree->node.addons, &host_impl, &host_impl);
    return &owner->host;
}

seaside_blur_host *seaside_blur_host_find(wlr_scene_tree *tree) {
    wlr_addon *addon = wlr_addon_find(&tree->node.addons, &host_impl, &host_impl);
    blur_host_addon *owner = nullptr;
    return addon ? &(wl_container_of(addon, owner, addon))->host : nullptr;
}

static bool has_texture(const struct wlr_scene_buffer *buffer) {
    // wlroots 0.20 may release a raw scene buffer after upload while the
    // cached texture remains in the scene. Borrow its cache during this pass.
    return buffer->buffer || buffer->WLR_PRIVATE.texture;
}

static struct wlr_box buffer_box(const struct wlr_scene_buffer *buffer, int x, int y) {
    if (buffer->dst_width > 0 && buffer->dst_height > 0) {
        return wlr_box{x, y, buffer->dst_width, buffer->dst_height};
    }
    int width = buffer->WLR_PRIVATE.buffer_width, height = buffer->WLR_PRIVATE.buffer_height;
    wlr_output_transform_coords(buffer->transform, &width, &height);
    return wlr_box{x, y, width, height};
}

static void collect_coverage(struct wlr_scene_node *node, const struct wlr_box *viewport,
                             pixman_region32_t *coverage, pixman_region32_t *opaque) {
    int x, y;
    if (!wlr_scene_node_coords(node, &x, &y)) {
        return;
    }
    if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_node *child;
        wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
            collect_coverage(child, viewport, coverage, opaque);
        }
    } else if (node->type == WLR_SCENE_NODE_RECT) {
        struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);
        const struct wlr_box box = {x, y, rect->width, rect->height};
        struct wlr_box visible;
        if (rect->color[3] == 1 && wlr_box_intersection(&visible, &box, viewport)) {
            pixman_region32_union_rect(opaque, opaque, visible.x, visible.y, visible.width,
                                       visible.height);
        }
    } else if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
        if (!has_texture(buffer) || buffer->opacity <= 0) {
            return;
        }
        const struct wlr_box box = buffer_box(buffer, x, y);
        struct wlr_box visible;
        if (!wlr_box_intersection(&visible, &box, viewport)) {
            return;
        }
        if (coverage) {
            pixman_region32_union_rect(coverage, coverage, visible.x, visible.y, visible.width,
                                       visible.height);
        }
        if (buffer->opacity < 1) {
            return;
        }
        if (buffer->WLR_PRIVATE.buffer_is_opaque) {
            pixman_region32_union_rect(opaque, opaque, visible.x, visible.y, visible.width,
                                       visible.height);
            return;
        }
        pixman_region32_t rendered_opaque;
        pixman_region32_init(&rendered_opaque);
        pixman_region32_copy(&rendered_opaque, &buffer->opaque_region);
        pixman_region32_translate(&rendered_opaque, x, y);
        pixman_region32_intersect_rect(&rendered_opaque, &rendered_opaque, visible.x, visible.y,
                                       visible.width, visible.height);
        pixman_region32_union(opaque, opaque, &rendered_opaque);
        pixman_region32_fini(&rendered_opaque);
    }
}

static bool collect_occluders(struct wlr_scene_node *node, const struct wlr_scene_node *stop,
                              const struct wlr_box *viewport, pixman_region32_t *opaque) {
    if (node == stop) {
        return true;
    }
    if (!node->enabled) {
        return false;
    }
    if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_node *child;
        wl_list_for_each_reverse(child, &wlr_scene_tree_from_node(node)->children, link) {
            if (collect_occluders(child, stop, viewport, opaque)) {
                return true;
            }
        }
    } else {
        collect_coverage(node, viewport, nullptr, opaque);
    }
    return false;
}

static struct wlr_box pass_destination(const struct blur_pass *pass, const struct wlr_box *box) {
    const double left = (double)box->x - pass->sample->x, top = (double)box->y - pass->sample->y;
    const int x = (int)lround(left * pass->scale_x), y = (int)lround(top * pass->scale_y);
    return wlr_box{x, y, (int)lround((left + box->width) * pass->scale_x) - x,
                   (int)lround((top + box->height) * pass->scale_y) - y};
}

static void record_draw(blur_pass *pass, const blur_draw &draw, wlr_scene_buffer *buffer,
                        wlr_drm_syncobj_timeline *wait_timeline = nullptr,
                        uint64_t wait_point = 0) {
    const size_t i = pass->count++;
    pass->unchanged = pass->unchanged && i < pass->items.size() && pass->items[i].draw == draw &&
                      (!buffer || draw.version != 0);
    if (pass->compare) {
        return;
    }
    if (i == pass->items.size()) {
        try {
            pass->items.emplace_back();
        } catch (const std::bad_alloc &) {
            pass->failed = true;
            return;
        }
    }
    auto &item = pass->items[i];
    item.draw = draw;
    item.buffer = buffer;
    item.wait_timeline = wait_timeline;
    item.wait_point = wait_point;
}

static void collect_rect(struct blur_pass *pass, struct wlr_scene_rect *rect, int x, int y) {
    const struct wlr_box box = {x, y, rect->width, rect->height};
    struct wlr_box visible;
    if (rect->color[3] > 0 && wlr_box_intersection(&visible, pass->sample, &box)) {
        const struct wlr_box dest = pass_destination(pass, &visible);
        if (!wlr_box_empty(&dest)) {
            blur_draw draw{};
            draw.dest = dest;
            draw.color = {rect->color[0], rect->color[1], rect->color[2], rect->color[3]};
            record_draw(pass, draw, nullptr);
        }
    }
}

static void crop_source(struct wlr_fbox *src, const struct wlr_scene_buffer *buffer,
                        const struct wlr_box *box, const struct wlr_box *visible) {
    int width = buffer->WLR_PRIVATE.buffer_width, height = buffer->WLR_PRIVATE.buffer_height;
    *src = buffer->src_box;
    if (wlr_fbox_empty(src)) {
        *src = wlr_fbox{0, 0, static_cast<double>(width), static_cast<double>(height)};
    }
    wlr_fbox_transform(src, src, buffer->transform, width, height);
    src->x += ((double)visible->x - box->x) * src->width / box->width;
    src->y += ((double)visible->y - box->y) * src->height / box->height;
    src->width *= (double)visible->width / box->width;
    src->height *= (double)visible->height / box->height;
    wlr_output_transform_coords(buffer->transform, &width, &height);
    wlr_fbox_transform(src, src, wlr_output_transform_invert(buffer->transform), width, height);
}

// The point after which a buffer may be read. False if the renderer can't wait.
static bool find_wait_point(wlr_renderer *renderer, const wlr_scene_buffer *buffer,
                            wlr_surface *surface, wlr_drm_syncobj_timeline **timeline,
                            uint64_t *point) {
    const auto *sync = surface ? wlr_linux_drm_syncobj_v1_get_surface_state(surface) : nullptr;
    if (!sync || !sync->acquire_timeline) {
        sync = surface ? seaside_wlr_attachment_sync(surface) : nullptr;
    }
    *timeline = sync ? sync->acquire_timeline : buffer->WLR_PRIVATE.wait_timeline;
    *point = sync ? sync->acquire_point : buffer->WLR_PRIVATE.wait_point;
    // The client may reuse the buffer as soon as the regular scene pass is
    // done with it. Only the OpenGL ES path has surely read it by then: it
    // waits for the result.
    return !*timeline || seaside_blur_waits_gles(renderer);
}

static void collect_buffer(struct blur_pass *pass, struct wlr_scene_buffer *buffer, int x, int y) {
    if (!has_texture(buffer) || buffer->opacity <= 0) {
        return;
    }
    const struct wlr_box box = buffer_box(buffer, x, y);
    struct wlr_box visible;
    if (!wlr_box_intersection(&visible, pass->sample, &box)) {
        return;
    }
    const struct wlr_box dest = pass_destination(pass, &visible);
    if (wlr_box_empty(&dest)) {
        return;
    }
    auto *surface = seaside_scene_buffer_surface(buffer);
    wlr_drm_syncobj_timeline *wait_timeline;
    uint64_t wait_point;
    if (!find_wait_point(pass->renderer, buffer, surface, &wait_timeline, &wait_point)) {
        pass->failed = true;
        return;
    }
    if (buffer->WLR_PRIVATE.texture && buffer->WLR_PRIVATE.texture->renderer != pass->renderer) {
        pass->failed = true;
        return;
    }
    blur_draw draw{};
    draw.version = content_version(buffer, surface);
    draw.dest = dest;
    crop_source(&draw.source, buffer, &box, &visible);
    draw.transform = wlr_output_transform_invert(buffer->transform);
    draw.filter = buffer->filter_mode;
    draw.transfer = buffer->transfer_function;
    draw.encoding = buffer->color_encoding;
    draw.range = buffer->color_range;
    draw.opacity = buffer->opacity;
    draw.primaries = buffer->primaries;
    record_draw(pass, draw, buffer, wait_timeline, wait_point);
}

static bool import_texture(blur_item &item, wlr_renderer *renderer) {
    auto *buffer = item.buffer;
    item.texture = buffer->WLR_PRIVATE.texture;
    if (!item.texture) {
        struct wlr_client_buffer *client = wlr_client_buffer_get(buffer->buffer);
        if (client) {
            item.texture = client->texture;
        } else {
            item.owned_texture.reset(wlr_texture_from_buffer(renderer, buffer->buffer));
            item.texture = item.owned_texture.get();
        }
    }
    return item.texture && item.texture->renderer == renderer;
}

static bool collect_backdrop(struct blur_pass *pass, struct wlr_scene_node *node) {
    if (node == pass->stop || pass->failed) {
        return true;
    }
    int x, y;
    if (!wlr_scene_node_coords(node, &x, &y)) {
        return false;
    }
    switch (node->type) {
    case WLR_SCENE_NODE_TREE: {
        struct wlr_scene_node *child;
        wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
            if (collect_backdrop(pass, child)) {
                return true;
            }
        }
        break;
    }
    case WLR_SCENE_NODE_RECT:
        collect_rect(pass, wlr_scene_rect_from_node(node), x, y);
        break;
    case WLR_SCENE_NODE_BUFFER:
        collect_buffer(pass, wlr_scene_buffer_from_node(node), x, y);
        break;
    }
    return false;
}

static bool read_backdrop(struct wlr_texture *texture, struct blur_image *image) {
    wlr_texture_read_pixels_options options{};
    options.data = image->pixels.data();
    options.format = wlr_texture_preferred_read_format(texture);
    options.stride = static_cast<uint32_t>(image->buffer.width * sizeof(uint32_t));
    if (options.format != DRM_FORMAT_XRGB8888 && options.format != DRM_FORMAT_ARGB8888 &&
        options.format != DRM_FORMAT_XBGR8888 && options.format != DRM_FORMAT_ABGR8888) {
        options.format = DRM_FORMAT_XRGB8888;
    }
    if (!wlr_texture_read_pixels(texture, &options)) {
        if (options.format == DRM_FORMAT_ABGR8888) {
            return false;
        }
        options.format = DRM_FORMAT_ABGR8888;
        if (!wlr_texture_read_pixels(texture, &options)) {
            return false;
        }
    }
    if (options.format == DRM_FORMAT_XBGR8888 || options.format == DRM_FORMAT_ABGR8888) {
        const size_t count = (size_t)image->buffer.width * image->buffer.height;
        for (size_t i = 0; i < count; ++i) {
            const uint32_t pixel = image->pixels[i];
            image->pixels[i] = ((pixel & 0xff) << 16) | (pixel & 0xff00) | ((pixel >> 16) & 0xff);
        }
    }
    return true;
}

static bool filter_image(struct blur_image *image, int radius, int passes);

static bool render_backdrop(struct blur_pass &backdrop, struct wlr_output *output,
                            struct blur_image *image, int radius, int passes) {
    struct wlr_renderer *renderer = output->renderer;
    struct wlr_allocator *allocator = output->allocator;
    for (auto &item : backdrop.items) {
        if (item.buffer && !import_texture(item, renderer)) {
            return false;
        }
    }
    const struct wlr_drm_format_set *formats =
        wlr_renderer_get_texture_formats(renderer, allocator->buffer_caps);
    const struct wlr_drm_format *format =
        formats ? wlr_drm_format_set_get(formats, DRM_FORMAT_XRGB8888) : nullptr;
    const int width = image->buffer.width, height = image->buffer.height;
    struct wlr_buffer *target =
        format ? wlr_allocator_create_buffer(allocator, width, height, format) : nullptr;
    if (!target) {
        return false;
    }
    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, target, nullptr);
    bool rendered = false;
    if (pass) {
        const wlr_render_rect_options clear{
            .box = {0, 0, width, height},
            .color = {0, 0, 0, 1},
            .clip = nullptr,
            .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
        };
        wlr_render_pass_add_rect(pass, &clear);
        for (const auto &item : backdrop.items) {
            if (item.buffer) {
                wlr_render_texture_options texture{};
                texture.texture = item.texture;
                texture.dst_box = item.draw.dest;
                texture.src_box = item.draw.source;
                texture.transform = item.draw.transform;
                texture.filter_mode = item.draw.filter;
                texture.transfer_function = item.draw.transfer;
                texture.color_encoding = item.draw.encoding;
                texture.color_range = item.draw.range;
                texture.wait_timeline = item.wait_timeline;
                texture.wait_point = item.wait_point;
                wlr_color_primaries primaries;
                texture.alpha = &item.draw.opacity;
                if (item.draw.primaries) {
                    wlr_color_primaries_from_named(&primaries, item.draw.primaries);
                    texture.primaries = &primaries;
                }
                wlr_render_pass_add_texture(pass, &texture);
            } else {
                wlr_render_rect_options rect{};
                rect.box = item.draw.dest;
                rect.color = item.draw.color;
                wlr_render_pass_add_rect(pass, &rect);
            }
        }
        if (wlr_render_pass_submit(pass)) {
            struct wlr_texture *texture = wlr_texture_from_buffer(renderer, target);
            // A handful of scan lines are cheaper to filter during the
            // ordinary readback than to submit as separate GPU dispatches.
            constexpr size_t min_gpu_pixel_passes = 16 * 1024;
            rendered = texture &&
                       ((image->pixels.size() * passes >= min_gpu_pixel_passes &&
                         seaside_blur_filter_gles(texture, radius, passes, image->pixels.data())) ||
                        (read_backdrop(texture, image) && filter_image(image, radius, passes)));
            wlr_texture_destroy(texture);
        }
    }
    if (!rendered) {
        seaside_blur_finish_gles(renderer);
    }
    for (auto &item : backdrop.items) {
        item.owned_texture.reset();
        item.texture = nullptr;
        item.buffer = nullptr;
        item.wait_timeline = nullptr;
    }
    wlr_buffer_drop(target);
    return rendered;
}

static int sample_index(int index, int count) {
    return index < 0 ? 0 : index >= count ? count - 1 : index;
}

static void filter_lines(uint32_t *out, const uint32_t *in, int length, int lines, int stride,
                         int offset, int radius) {
    const unsigned span = 2u * radius + 1;
    for (int line = 0; line < lines; ++line) {
        const uint32_t *source = in + line * offset;
        uint32_t *target = out + line * offset;
        unsigned r = 0, g = 0, b = 0;
        for (int index = -radius; index <= radius; ++index) {
            const uint32_t pixel = source[sample_index(index, length) * stride];
            r += (pixel >> 16) & 0xff;
            g += (pixel >> 8) & 0xff;
            b += pixel & 0xff;
        }
        for (int index = 0; index < length; ++index) {
            target[index * stride] =
                UINT32_C(0xff000000) | ((r / span) << 16) | ((g / span) << 8) | (b / span);
            const uint32_t head = source[sample_index(index + radius + 1, length) * stride];
            const uint32_t tail = source[sample_index(index - radius, length) * stride];
            r = r + ((head >> 16) & 0xff) - ((tail >> 16) & 0xff);
            g = g + ((head >> 8) & 0xff) - ((tail >> 8) & 0xff);
            b = b + (head & 0xff) - (tail & 0xff);
        }
    }
}

static bool filter_image(struct blur_image *image, int radius, int passes) {
    const int width = image->buffer.width, height = image->buffer.height;
    if (width <= 0 || height <= 0) {
        return false;
    }
    uint32_t *scratch = static_cast<uint32_t *>(malloc((size_t)width * height * sizeof(*scratch)));
    if (!scratch) {
        return false;
    }
    for (int pass = 0; pass < passes; ++pass) {
        filter_lines(scratch, image->pixels.data(), width, height, 1, width, radius);
        filter_lines(image->pixels.data(), scratch, height, width, width, 1, radius);
    }
    free(scratch);
    return true;
}

static bool ignore_blur_input(struct wlr_scene_buffer *buffer, double *sx, double *sy) noexcept {
    (void)buffer;
    (void)sx;
    (void)sy;
    return false;
}

// One texture for all the nodes that show an image. Without it each node would
// upload its own copy. The caller unlocks the buffer.
static struct wlr_buffer *share_image(struct blur_image *image, struct wlr_renderer *renderer) {
    struct wlr_client_buffer *shared = wlr_client_buffer_create(&image->buffer, renderer);
    return shared ? &shared->base : wlr_buffer_lock(&image->buffer);
}

static struct blur_patch *create_patch(struct seaside_scene_blur *blur,
                                       struct wlr_scene_tree *window, struct wlr_output *output,
                                       const struct wlr_box *sample,
                                       const pixman_region32_t *region, struct blur_image *image,
                                       float opacity) {
    struct blur_patch *patch = new (std::nothrow) blur_patch{};
    if (!patch) {
        return nullptr;
    }
    patch->tree = wlr_scene_tree_create(window);
    if (!patch->tree) {
        delete patch;
        return nullptr;
    }
    patch->output = output;
    patch->renderer = output->renderer;
    patch->renderer_destroy.notify = patch_renderer_destroy;
    wl_signal_add(&patch->renderer->events.destroy, &patch->renderer_destroy);
    patch->sample = *sample;
    patch->image = image;
    wlr_buffer_lock(&image->buffer);
    pixman_region32_init(&patch->region);
    pixman_region32_copy(&patch->region, region);
    wl_list_insert(&blur->patches, &patch->link);
    wlr_scene_node_lower_to_bottom(&patch->tree->node);
    // Shown at the end, so that the scene is updated once and not for each node.
    wlr_scene_node_set_enabled(&patch->tree->node, false);
    int x, y, count;
    wlr_scene_node_coords(&window->node, &x, &y);
    wlr_scene_node_set_position(&patch->tree->node, sample->x - x, sample->y - y);
    const pixman_box32_t *rects = pixman_region32_rectangles(&patch->region, &count);
    const double sx = (double)image->buffer.width / sample->width;
    const double sy = (double)image->buffer.height / sample->height;
    struct wlr_buffer *shared = share_image(image, output->renderer);
    for (int i = 0; i < count; ++i) {
        const pixman_box32_t r = rects[i];
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_create(patch->tree, shared);
        if (!buffer) {
            wlr_buffer_unlock(shared);
            destroy_patch(patch);
            return nullptr;
        }
        seaside_scene_blur_mark_image(buffer, true);
        buffer->point_accepts_input = ignore_blur_input;
        const wlr_fbox source{
            (r.x1 - sample->x) * sx,
            (r.y1 - sample->y) * sy,
            (r.x2 - r.x1) * sx,
            (r.y2 - r.y1) * sy,
        };
        wlr_scene_buffer_set_source_box(buffer, &source);
        wlr_scene_buffer_set_dest_size(buffer, r.x2 - r.x1, r.y2 - r.y1);
        wlr_scene_buffer_set_opacity(buffer, opacity);
        wlr_scene_node_set_position(&buffer->node, r.x1 - sample->x, r.y1 - sample->y);
    }
    wlr_buffer_unlock(shared);
    wlr_scene_node_set_enabled(&patch->tree->node, true);
    return patch;
}

static struct blur_patch *output_patch(struct seaside_scene_blur *blur, struct wlr_output *output) {
    if (blur) {
        struct blur_patch *patch;
        wl_list_for_each(patch, &blur->patches, link) {
            if (patch->output == output) {
                return patch;
            }
        }
    }
    return nullptr;
}

static struct wlr_box sample_box(const pixman_box32_t *extents, const struct wlr_box *viewport,
                                 int padding) {
    const int64_t min_x = (int64_t)extents->x1 - padding, min_y = (int64_t)extents->y1 - padding;
    const int64_t max_x = (int64_t)extents->x2 + padding, max_y = (int64_t)extents->y2 + padding;
    const int64_t end_x = (int64_t)viewport->x + viewport->width,
                  end_y = (int64_t)viewport->y + viewport->height;
    const int x = min_x < viewport->x ? viewport->x : (int)min_x;
    const int y = min_y < viewport->y ? viewport->y : (int)min_y;
    return wlr_box{x, y, (int)((max_x > end_x ? end_x : max_x) - x),
                   (int)((max_y > end_y ? end_y : max_y) - y)};
}

// Makes the next frame draw all of a patch. wlroots rounds the changed part of a
// new buffer down to whole pixels of it, and one of those covers several on the
// screen, so narrow pieces would keep their old look.
static void redraw_patch(const struct blur_patch *patch) {
    struct wlr_scene_tree *root = patch->tree;
    while (root->node.parent) {
        root = root->node.parent;
    }
    struct wlr_scene *scene = wl_container_of(root, scene, tree);
    struct wlr_output *output = patch->output;
    struct wlr_scene_output *view, *found = nullptr;
    wl_list_for_each(view, &scene->outputs, link) {
        found = view->output == output ? view : found;
    }
    if (!found) {
        return;
    }
    int width, height;
    wlr_output_transformed_resolution(output, &width, &height);
    pixman_region32_t damage;
    pixman_region32_init(&damage);
    pixman_region32_copy(&damage, &patch->region);
    pixman_region32_translate(&damage, -found->x, -found->y);
    wlr_region_scale(&damage, &damage, output->scale);
    if (floorf(output->scale) != output->scale) {
        wlr_region_expand(&damage, &damage, 1);
    }
    wlr_region_transform(&damage, &damage, wlr_output_transform_invert(output->transform), width,
                         height);
    pixman_region32_intersect_rect(&damage, &damage, 0, 0, output->width, output->height);
    wlr_damage_ring_add(&found->damage_ring, &damage);
    auto *pending = &found->WLR_PRIVATE.pending_commit_damage;
    pixman_region32_union(pending, pending, &damage);
    pixman_region32_fini(&damage);
    wlr_output_schedule_frame(output);
}

static void update_patch(struct blur_patch *patch, struct wlr_scene_tree *window,
                         struct blur_image *image, float opacity) {
    int x, y;
    wlr_scene_node_coords(&window->node, &x, &y);
    wlr_scene_node_set_position(&patch->tree->node, patch->sample.x - x, patch->sample.y - y);
    const bool changed = image && patch->image->pixels != image->pixels;
    struct wlr_buffer *shared = changed ? share_image(image, patch->renderer) : nullptr;
    struct wlr_scene_node *node;
    wl_list_for_each(node, &patch->tree->children, link) {
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
        if (changed) {
            wlr_scene_buffer_set_buffer(buffer, shared);
            seaside_scene_blur_mark_image(buffer, true);
        }
        wlr_scene_buffer_set_opacity(buffer, opacity);
    }
    if (changed) {
        redraw_patch(patch);
        wlr_buffer_unlock(shared);
        wlr_buffer_lock(&image->buffer);
        wlr_buffer_unlock(&patch->image->buffer);
        patch->image = image;
    }
}

namespace {

// Where and how to blur behind a window on one output.
struct BlurPlan {
    explicit BlurPlan(const seaside_blur_request &request);
    ~BlurPlan() { pixman_region32_fini(&coverage); }
    BlurPlan(const BlurPlan &) = delete;
    BlurPlan &operator=(const BlurPlan &) = delete;

    bool empty() const { return !pixman_region32_not_empty(&coverage); }
    bool fits(const blur_patch *patch, const wlr_renderer *renderer) const {
        return patch && patch->renderer == renderer && patch->sample == sample &&
               patch->image->buffer.width == width && patch->image->buffer.height == height &&
               patch->radius == radius && patch->passes == passes &&
               pixman_region32_equal(&patch->region, &coverage);
    }
    blur_pass pass(const seaside_blur_request &request, std::vector<blur_item> &items) const {
        return {.renderer = request.output->renderer,
                .stop = &request.window->node,
                .sample = &sample,
                .scale_x = (double)width / sample.width,
                .scale_y = (double)height / sample.height,
                .items = items};
    }

    // Empty if there is nothing to blur.
    pixman_region32_t coverage;
    wlr_box sample{};
    int width = 0, height = 0, radius = 0, passes = 0;
    float opacity = 0;
};

BlurPlan::BlurPlan(const seaside_blur_request &request) {
    pixman_region32_init(&coverage);
    const auto &viewport = request.viewport;
    if (!pixman_region32_not_empty(request.area) || !request.output->renderer ||
        !request.output->allocator || wlr_box_empty(&viewport) || !isfinite(request.strength) ||
        request.strength <= 0) {
        return;
    }
    pixman_region32_t opaque;
    pixman_region32_init(&opaque);
    collect_coverage(&request.content->node, &viewport, &coverage, &opaque);
    pixman_region32_intersect(&coverage, &coverage, request.area);
    // Rounded window corners show what lies behind them unblurred.
    wlr_scene_node_subtract_rounded_clip(&request.content->node, &coverage);
    if (!empty()) {
        // Remove coverage already hidden by a higher opaque node (including
        // the fullscreen backing rectangle). Invisible effects need no pass.
        collect_occluders(&request.stack->node, &request.window->node, &viewport, &opaque);
    }
    pixman_region32_subtract(&coverage, &coverage, &opaque);
    pixman_region32_fini(&opaque);
    if (pixman_region32_n_rects(&coverage) > max_blur_rects) {
        pixman_region32_clear(&coverage);
    }
    if (empty()) {
        return;
    }
    const int extent = viewport.width > viewport.height ? viewport.width : viewport.height;
    int scale = (extent - 1) / BLUR_MAX_DIMENSION + 1;
    if (scale < BLUR_DOWNSAMPLE) {
        scale = BLUR_DOWNSAMPLE;
    }
    const double strength = fmin(request.strength, 1);
    passes = request.passes < 1                 ? 1
             : request.passes > BLUR_MAX_PASSES ? BLUR_MAX_PASSES
                                                : request.passes;
    radius = (int)fmax(1, round(6 * strength));
    opacity = (float)fmin(1, strength * 6);
    sample = sample_box(pixman_region32_extents(&coverage), &viewport, radius * passes * scale);
    width = (sample.width - 1) / scale + 1;
    height = (sample.height - 1) / scale + 1;
}

} // namespace

bool seaside_scene_blur_update(struct seaside_scene_blur **blur,
                               const seaside_blur_request &request) {
    struct wlr_output *output = request.output;
    const BlurPlan plan(request);
    struct blur_patch *patch = output_patch(*blur, output);
    if (plan.empty()) {
        if (patch) {
            destroy_patch(patch);
        }
        return false;
    }
    bool applied = false;
    const bool fits = plan.fits(patch, output->renderer);
    auto items = patch ? std::move(patch->items) : std::vector<blur_item>{};
    blur_pass backdrop = plan.pass(request, items);
    if (collect_backdrop(&backdrop, &request.stack->node) && !backdrop.failed) {
        const bool unchanged = fits && backdrop.unchanged && backdrop.count == items.size();
        items.resize(backdrop.count);
        struct blur_image *image = unchanged ? nullptr : new_image(plan.width, plan.height);
        const bool ready = unchanged || (image && render_backdrop(backdrop, output, image,
                                                                  plan.radius, plan.passes));
        if (ready && fits) {
            update_patch(patch, request.window, image, plan.opacity);
            applied = true;
        } else if (ready && image) {
            if (!*blur) {
                *blur = static_cast<seaside_scene_blur *>(calloc(1, sizeof(**blur)));
                if (*blur) {
                    wl_list_init(&(*blur)->patches);
                }
            }
            if (*blur) {
                if (patch) {
                    destroy_patch(patch);
                    patch = nullptr;
                }
                patch = create_patch(*blur, request.window, output, &plan.sample, &plan.coverage,
                                     image, plan.opacity);
                applied = patch != nullptr;
            }
        }
        if (applied) {
            patch->items = std::move(items);
            patch->radius = plan.radius;
            patch->passes = plan.passes;
        }
        if (image) {
            wlr_buffer_drop(&image->buffer);
        }
    }
    if (!applied && patch) {
        destroy_patch(patch);
    }
    return applied;
}

bool seaside_scene_blur_outdated(struct seaside_scene_blur *blur,
                                 const seaside_blur_request &request) {
    const BlurPlan plan(request);
    struct blur_patch *patch = output_patch(blur, request.output);
    if (plan.empty()) {
        return patch != nullptr;
    }
    std::vector<blur_item> none;
    blur_pass backdrop = plan.pass(request, patch ? patch->items : none);
    backdrop.compare = true;
    if (!collect_backdrop(&backdrop, &request.stack->node) || backdrop.failed) {
        return patch != nullptr;
    }
    return !plan.fits(patch, request.output->renderer) || !backdrop.unchanged ||
           backdrop.count != patch->items.size();
}
