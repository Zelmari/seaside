#include "legacy_capture.hpp"

#include "wlr_compat.hpp"

#include "wlr-screencopy-unstable-v1-server-protocol.h"

#include <algorithm>
#include <drm_fourcc.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <new>
#include <span>
#include <type_traits>
#include <unistd.h>
#include <wayland-server-core.h>
extern "C" {
#include <wlr/render/dmabuf.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>
}

namespace seaside {

struct LegacyCaptureState {
    struct wl_global *global;
    struct wl_list clients;
    struct wl_list frames;
    struct wl_list jobs;
    LegacyCaptureObserver *observer;
};

struct cursor_stamp {
    const struct wlr_texture *texture;
    double x, y;
};

struct legacy_client {
    LegacyCaptureState *capture;
    struct wl_resource *resource;
    struct wl_list link;
    struct wlr_output *previous_output;
    struct wlr_box previous_box;
    struct cursor_stamp cursor;
    uint64_t revision;
    size_t references;
};

struct legacy_frame {
    struct legacy_client *client;
    struct wl_resource *resource;
    struct wl_list link;
    struct wlr_output *output;
    struct wlr_box box;
    struct wlr_buffer *target;
    const struct wlr_drm_format *dmabuf_format;
    struct dma_job *job;
    struct timespec presented;
    struct cursor_stamp cursor;
    uint64_t revision;
    bool dma_copy;
    bool with_cursor;
    bool with_damage;
};

// A client can destroy the protocol frame (or the output can disappear)
// while the GPU still owns these buffers. Only the completion owns the locks.
struct dma_job {
    struct wl_list link;
    struct legacy_frame *frame;
    struct wlr_buffer *source, *target;
    struct wlr_output *output; // Identity for backpressure; never dereferenced.
    struct wlr_drm_syncobj_timeline *timeline;
    struct wlr_drm_syncobj_timeline_waiter waiter;
};

static_assert(std::is_standard_layout_v<dma_job>);
static_assert(std::is_standard_layout_v<legacy_client>);
static_assert(std::is_standard_layout_v<legacy_frame>);

static void client_unref(struct legacy_client *client) noexcept {
    if (--client->references == 0) {
        wl_list_remove(&client->link);
        delete client;
    }
}

static void frame_finish(struct legacy_frame *frame) noexcept {
    if (frame->job) {
        frame->job->frame = nullptr;
    }
    if (frame->target) {
        LegacyCaptureState *capture = frame->client->capture;
        capture->observer->legacy_capture_active(frame->output, false);
        wlr_buffer_unlock(frame->target);
    }
    wl_list_remove(&frame->link);
    wl_resource_set_user_data(frame->resource, nullptr);
    client_unref(frame->client);
    delete frame;
}

static void frame_fail(struct legacy_frame *frame) noexcept {
    zwlr_screencopy_frame_v1_send_failed(frame->resource);
    frame_finish(frame);
}

static void request_destroy(struct wl_client *client, struct wl_resource *resource) noexcept {
    (void)client;
    wl_resource_destroy(resource);
}

static void resource_destroy_frame(struct wl_resource *resource) noexcept {
    auto *frame = static_cast<legacy_frame *>(wl_resource_get_user_data(resource));
    if (frame) {
        frame_finish(frame);
    }
}

static void copy_request(struct wl_resource *resource, struct wl_resource *target,
                         bool with_damage) noexcept {
    auto *frame = static_cast<legacy_frame *>(wl_resource_get_user_data(resource));
    if (!frame) {
        // A copy request can cross a failed event (e.g. output unplug).
        return;
    }
    if (frame->target) {
        wl_resource_post_error(resource, ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED,
                               "screencopy frame was already used");
        return;
    }

    struct wlr_buffer *buffer = wlr_buffer_try_from_resource(target);
    bool valid = false;
    if (buffer && buffer->width == frame->box.width && buffer->height == frame->box.height) {
        struct wlr_dmabuf_attributes dma;
        struct wlr_shm_attributes shm;
        if (wlr_buffer_get_dmabuf(buffer, &dma)) {
            const auto *format = frame->dmabuf_format;
            valid = format && format->format == dma.format;
            if (valid &&
                !std::ranges::contains(std::span(format->modifiers, format->len), dma.modifier)) {
                // v3 cannot tell the client which modifiers are renderable.
                // Leave its connection usable so it can retry with SHM.
                wlr_buffer_unlock(buffer);
                frame_fail(frame);
                return;
            }
            frame->dma_copy = valid;
        } else {
            valid = wlr_buffer_get_shm(buffer, &shm) && shm.format == DRM_FORMAT_XRGB8888 &&
                    shm.stride == frame->box.width * 4;
        }
    }
    if (!valid) {
        wlr_buffer_unlock(buffer);
        wl_resource_post_error(resource, ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
                               "screencopy buffer does not match the advertised attributes");
        return;
    }
    frame->target = buffer;
    frame->with_damage = with_damage;
    LegacyCaptureState *capture = frame->client->capture;
    capture->observer->legacy_capture_active(frame->output, true);
}

static void request_copy(struct wl_client *client, struct wl_resource *resource,
                         struct wl_resource *target) noexcept {
    (void)client;
    copy_request(resource, target, false);
}

static void request_copy_damage(struct wl_client *client, struct wl_resource *resource,
                                struct wl_resource *target) noexcept {
    (void)client;
    copy_request(resource, target, true);
}

static const struct zwlr_screencopy_frame_v1_interface frame_impl = {
    .copy = request_copy,
    .destroy = request_destroy,
    .copy_with_damage = request_copy_damage,
};

static int scaled_coordinate(int64_t coordinate, float scale, int limit) noexcept {
    const double scaled = (double)coordinate * scale + 0.5;
    return scaled <= 0.0 ? 0 : scaled >= limit ? limit : (int)scaled;
}

static struct wlr_box capture_box(struct wlr_output *output,
                                  const struct wlr_box *region) noexcept {
    if (!region) {
        return wlr_box{.x = 0, .y = 0, .width = output->width, .height = output->height};
    }
    if (region->width <= 0 || region->height <= 0) {
        return {};
    }
    int width, height;
    wlr_output_transformed_resolution(output, &width, &height);
    const int left = scaled_coordinate(region->x, output->scale, width);
    const int top = scaled_coordinate(region->y, output->scale, height);
    const int right = scaled_coordinate((int64_t)region->x + region->width, output->scale, width);
    const int bottom =
        scaled_coordinate((int64_t)region->y + region->height, output->scale, height);
    const struct wlr_box box = {.x = left, .y = top, .width = right - left, .height = bottom - top};
    struct wlr_box transformed;
    wlr_box_transform(&transformed, &box, wlr_output_transform_invert(output->transform), width,
                      height);
    return transformed;
}

static void create_frame(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                         bool cursor, struct wl_resource *output_resource,
                         const struct wlr_box *region) noexcept {
    struct wl_resource *resource = wl_resource_create(client, &zwlr_screencopy_frame_v1_interface,
                                                      wl_resource_get_version(manager), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &frame_impl, nullptr, resource_destroy_frame);
    auto *state = static_cast<legacy_client *>(wl_resource_get_user_data(manager));
    struct wlr_output *output = wlr_output_from_resource(output_resource);
    const auto *formats =
        state && output ? state->capture->observer->legacy_capture_formats(output) : nullptr;
    if (!formats) {
        zwlr_screencopy_frame_v1_send_failed(resource);
        return;
    }
    const struct wlr_box box = capture_box(output, region);
    if (box.width <= 0 || box.width > INT_MAX / 4 || box.height <= 0) {
        zwlr_screencopy_frame_v1_send_failed(resource);
        return;
    }
    auto *frame = new (std::nothrow) legacy_frame{};
    if (!frame) {
        wl_client_post_no_memory(client);
        return;
    }
    frame->client = state;
    frame->resource = resource;
    frame->output = output;
    frame->box = box;
    frame->with_cursor = cursor;
    ++state->references;
    wl_list_insert(&state->capture->frames, &frame->link);
    wl_resource_set_user_data(resource, frame);
    zwlr_screencopy_frame_v1_send_buffer(resource, WL_SHM_FORMAT_XRGB8888, box.width, box.height,
                                         box.width * 4);
    if (wl_resource_get_version(resource) >= ZWLR_SCREENCOPY_FRAME_V1_BUFFER_DONE_SINCE_VERSION) {
        for (const uint32_t format : {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888}) {
            if (wlr_drm_format_set_has(formats, format, DRM_FORMAT_MOD_LINEAR)) {
                frame->dmabuf_format = wlr_drm_format_set_get(formats, format);
                break;
            }
        }
        if (frame->dmabuf_format) {
            zwlr_screencopy_frame_v1_send_linux_dmabuf(resource, frame->dmabuf_format->format,
                                                       box.width, box.height);
        }
        zwlr_screencopy_frame_v1_send_buffer_done(resource);
    }
}

static void request_output(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                           int32_t cursor, struct wl_resource *output) noexcept {
    create_frame(client, manager, id, cursor != 0, output, nullptr);
}

static void request_region(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                           int32_t cursor, struct wl_resource *output, int32_t x, int32_t y,
                           int32_t width, int32_t height) noexcept {
    const struct wlr_box region = {.x = x, .y = y, .width = width, .height = height};
    create_frame(client, manager, id, cursor != 0, output, &region);
}

static const struct zwlr_screencopy_manager_v1_interface manager_impl = {
    .capture_output = request_output,
    .capture_output_region = request_region,
    .destroy = request_destroy,
};

static void resource_destroy_manager(struct wl_resource *resource) noexcept {
    auto *client = static_cast<legacy_client *>(wl_resource_get_user_data(resource));
    if (client) {
        client->resource = nullptr;
        client_unref(client);
    }
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) noexcept {
    auto *capture = static_cast<LegacyCaptureState *>(data);
    uid_t uid;
    wl_client_get_credentials(client, nullptr, &uid, nullptr);
    if (uid != geteuid()) {
        wl_client_post_implementation_error(client, "screencopy requires same-user access");
        return;
    }
    auto *state = new (std::nothrow) legacy_client{};
    if (!state) {
        wl_client_post_no_memory(client);
        return;
    }
    state->resource =
        wl_resource_create(client, &zwlr_screencopy_manager_v1_interface, (int)version, id);
    if (!state->resource) {
        delete state;
        wl_client_post_no_memory(client);
        return;
    }
    state->capture = capture;
    state->references = 1;
    wl_list_insert(&capture->clients, &state->link);
    wl_resource_set_implementation(state->resource, &manager_impl, state, resource_destroy_manager);
}

LegacyCapture create_legacy_capture(wl_display *display, LegacyCaptureObserver &observer) noexcept {
    auto *capture = new (std::nothrow) LegacyCaptureState{};
    if (!capture) {
        return {};
    }
    capture->observer = &observer;
    wl_list_init(&capture->clients);
    wl_list_init(&capture->frames);
    wl_list_init(&capture->jobs);
    capture->global =
        wl_global_create(display, &zwlr_screencopy_manager_v1_interface, 3, capture, bind_manager);
    if (!capture->global) {
        delete capture;
        return nullptr;
    }
    return LegacyCapture(capture);
}

static void job_finish(struct dma_job *job) noexcept {
    wlr_drm_syncobj_timeline_waiter_finish(&job->waiter);
    wlr_drm_syncobj_timeline_unref(job->timeline);
    wlr_buffer_unlock(job->source);
    wlr_buffer_unlock(job->target);
    wl_list_remove(&job->link);
    delete job;
}

void LegacyCaptureDeleter::operator()(LegacyCaptureState *capture) const noexcept {
    if (!capture) {
        return;
    }
    struct legacy_frame *frame, *next;
    wl_list_for_each_safe(frame, next, &capture->frames, link) {
        frame_fail(frame);
    }
    struct dma_job *job, *next_job;
    wl_list_for_each_safe(job, next_job, &capture->jobs, link) {
        job_finish(job);
    }
    struct legacy_client *client, *remaining;
    wl_list_for_each_safe(client, remaining, &capture->clients, link) {
        wl_resource_set_user_data(client->resource, nullptr);
        client_unref(client);
    }
    wl_global_destroy(capture->global);
    delete capture;
}

void legacy_capture_output_lost(LegacyCaptureState *capture, struct wlr_output *output) noexcept {
    struct legacy_frame *frame, *next;
    wl_list_for_each_safe(frame, next, &capture->frames, link) {
        if (frame->output == output) {
            frame_fail(frame);
        }
    }
    struct dma_job *job;
    wl_list_for_each(job, &capture->jobs, link) {
        if (job->output == output) {
            job->output = nullptr;
        }
    }
    struct legacy_client *client;
    wl_list_for_each(client, &capture->clients, link) {
        if (client->previous_output == output) {
            client->previous_output = nullptr;
        }
    }
}

bool legacy_capture_wants_cursor(const LegacyCaptureState *capture,
                                 struct wlr_output *output) noexcept {
    const struct legacy_frame *frame;
    wl_list_for_each(frame, &capture->frames, link) {
        if (frame->output == output && frame->target && !frame->job && frame->with_cursor) {
            return true;
        }
    }
    return false;
}

static struct cursor_stamp current_cursor(const struct legacy_frame *frame) noexcept {
    const struct wlr_output_cursor *cursor = frame->output->hardware_cursor;
    if (frame->with_cursor && cursor && cursor->enabled && cursor->visible && cursor->texture) {
        return cursor_stamp{.texture = cursor->texture,
                            .x = cursor->x - cursor->hotspot_x,
                            .y = cursor->y - cursor->hotspot_y};
    }
    return {};
}

static bool changed(const struct legacy_frame *frame, uint64_t revision,
                    struct cursor_stamp stamp) noexcept {
    const struct legacy_client *state = frame->client;
    const struct wlr_box *a = &state->previous_box;
    const struct wlr_box *b = &frame->box;
    return state->previous_output != frame->output || state->revision != revision || a->x != b->x ||
           a->y != b->y || a->width != b->width || a->height != b->height ||
           state->cursor.texture != stamp.texture || state->cursor.x != stamp.x ||
           state->cursor.y != stamp.y;
}

static bool read_pixels(const struct legacy_frame *frame, struct wlr_texture *texture) noexcept {
    void *pixels;
    uint32_t format;
    size_t stride;
    bool copied = false;
    if (wlr_buffer_begin_data_ptr_access(frame->target, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &pixels,
                                         &format, &stride)) {
        if (format == DRM_FORMAT_XRGB8888 && stride == (size_t)frame->box.width * 4) {
            const struct wlr_texture_read_pixels_options options = {
                .data = pixels,
                .format = format,
                .stride = static_cast<uint32_t>(stride),
                .dst_x = 0,
                .dst_y = 0,
                .src_box = frame->box,
            };
            copied = wlr_texture_read_pixels(texture, &options);
        }
        wlr_buffer_end_data_ptr_access(frame->target);
    }
    return copied;
}

static void frame_ready(struct legacy_frame *frame) noexcept {
    auto *client = frame->client;
    client->previous_output = frame->output;
    client->previous_box = frame->box;
    client->cursor = frame->cursor;
    client->revision = frame->revision;
    zwlr_screencopy_frame_v1_send_flags(frame->resource, 0);
    if (frame->with_damage) {
        zwlr_screencopy_frame_v1_send_damage(frame->resource, 0, 0, frame->box.width,
                                             frame->box.height);
    }
    const uint64_t seconds = frame->presented.tv_sec;
    zwlr_screencopy_frame_v1_send_ready(frame->resource, seconds >> 32, seconds,
                                        frame->presented.tv_nsec);
    frame_finish(frame);
}

static void dma_complete(struct wlr_drm_syncobj_timeline_waiter *waiter) noexcept {
    struct dma_job *job = wl_container_of(waiter, job, waiter);
    if (job->frame) {
        bool signaled = false;
        if (wlr_drm_syncobj_timeline_check(job->timeline, 1, 0, &signaled) && signaled) {
            frame_ready(job->frame);
        } else {
            frame_fail(job->frame);
        }
    }
    job_finish(job);
}

static bool publish_fence(struct wlr_buffer *buffer, uint32_t access, int fd) noexcept {
    struct wlr_dmabuf_attributes dma;
    if (!wlr_buffer_get_dmabuf(buffer, &dma)) {
        return false;
    }
    struct dma_buf_import_sync_file fence{.flags = access, .fd = fd};
    for (int plane = 0; plane < dma.n_planes; ++plane) {
        if (drmIoctl(dma.fd[plane], DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &fence) < 0) {
            return false;
        }
    }
    return true;
}

static bool render_to_dmabuf(struct legacy_frame *frame, struct wlr_buffer *source,
                             struct wlr_texture *texture) noexcept {
    auto *capture = frame->client->capture;
    // A slow/cancelled client must not pin the output's entire swapchain.
    int on_output = 0;
    struct dma_job *pending;
    wl_list_for_each(pending, &capture->jobs, link) {
        on_output += pending->output == frame->output;
    }
    if (on_output >= WLR_SWAPCHAIN_CAP - 2 || wl_list_length(&capture->jobs) >= 16) {
        return false;
    }
    auto *job = new (std::nothrow) dma_job{};
    if (!job) {
        return false;
    }
    auto *renderer = frame->output->renderer;
    job->timeline = wlr_drm_syncobj_timeline_create(wlr_renderer_get_drm_fd(renderer));
    auto *display = wl_client_get_display(wl_resource_get_client(frame->resource));
    // Arm before submitting, so a failed allocation never leaves untracked work.
    if (!job->timeline ||
        !wlr_drm_syncobj_timeline_waiter_init(&job->waiter, job->timeline, 1, 0,
                                              wl_display_get_event_loop(display), dma_complete)) {
        wlr_drm_syncobj_timeline_unref(job->timeline);
        delete job;
        return false;
    }
    job->source = wlr_buffer_lock(source);
    job->target = wlr_buffer_lock(frame->target);
    job->output = frame->output;
    wl_list_insert(&capture->jobs, &job->link);
    wlr_buffer_pass_options sync{};
    sync.signal_timeline = job->timeline;
    sync.signal_point = 1;
    auto *pass = wlr_renderer_begin_buffer_pass(renderer, job->target, &sync);
    if (!pass) {
        job_finish(job);
        return false;
    }
    const auto &box = frame->box;
    wlr_render_texture_options options{};
    options.texture = texture;
    options.src_box = {double(box.x), double(box.y), double(box.width), double(box.height)};
    options.dst_box = {0, 0, box.width, box.height};
    options.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_texture(pass, &options);
    if (!wlr_render_pass_submit(pass)) {
        job_finish(job);
        return false;
    }
    // Explicit signalling replaces the renderer's implicit release fences.
    // Preserve linux-dmabuf ordering for future users of BOTH buffers,
    // including if the client destroys its frame before the fence fires.
    const int fd = wlr_drm_syncobj_timeline_export_sync_file(job->timeline, 1);
    if (fd < 0) {
        return false; // The job still owns its buffers until completion.
    }
    const bool readable = publish_fence(job->target, DMA_BUF_SYNC_WRITE, fd);
    const bool reusable = publish_fence(job->source, DMA_BUF_SYNC_READ, fd);
    close(fd);
    if (!readable || !reusable) {
        return false;
    }
    frame->job = job;
    job->frame = frame;
    return true;
}

static bool copy_pixels(struct legacy_frame *frame, struct wlr_buffer *source) noexcept {
    const auto &box = frame->box;
    if (!source || box.x < 0 || box.y < 0 || box.x > source->width - box.width ||
        box.y > source->height - box.height) {
        return false;
    }
    auto *texture = wlr_texture_from_buffer(frame->output->renderer, source);
    if (!texture) {
        return false;
    }
    const bool copied =
        frame->dma_copy ? render_to_dmabuf(frame, source, texture) : read_pixels(frame, texture);
    wlr_texture_destroy(texture);
    return copied;
}

void legacy_capture_present(LegacyCaptureState *capture, struct wlr_output *output,
                            struct wlr_buffer *buffer, struct wlr_buffer *cursor_buffer,
                            const std::timespec &when, uint64_t content_revision) noexcept {
    struct legacy_frame *frame, *next;
    wl_list_for_each_safe(frame, next, &capture->frames, link) {
        if (frame->output != output || !frame->target || frame->job) {
            continue;
        }
        const struct cursor_stamp stamp = current_cursor(frame);
        if (frame->with_damage && !changed(frame, content_revision, stamp)) {
            continue;
        }
        struct wlr_buffer *source = frame->with_cursor ? cursor_buffer : buffer;
        if (!copy_pixels(frame, source)) {
            frame_fail(frame);
            continue;
        }
        frame->presented = when;
        frame->cursor = stamp;
        frame->revision = content_revision;
        if (!frame->job) {
            frame_ready(frame);
        }
    }
}

} // namespace seaside
