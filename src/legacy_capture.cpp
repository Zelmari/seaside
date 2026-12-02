#include "legacy_capture.hpp"
#include "legacy_dma_copy.hpp"

#include "wlr_compat.hpp"

#include "wlr-screencopy-unstable-v1-server-protocol.h"

#include <algorithm>
#include <drm_fourcc.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <new>
#include <poll.h>
#include <span>
#include <type_traits>
#include <unistd.h>
#include <wayland-server-core.h>
extern "C" {
#include <wlr/render/dmabuf.h>
#include <wlr/render/drm_format_set.h>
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
    uintptr_t output_id; // Remains charged after modesets, even if the frame is cancelled.
    struct wl_event_loop *loop;
    struct wl_event_source *watch, *timeout;
    int acquires[3 * WLR_DMABUF_MAX_PLANES]; // primary, composited source, destination
    unsigned acquire_count;
    int completion_fd = -1;
    bool success;
};

static_assert(std::is_standard_layout_v<dma_job>);
static_assert(std::is_standard_layout_v<legacy_client>);
static_assert(std::is_standard_layout_v<legacy_frame>);

static void job_finish(struct dma_job *job) noexcept;

static void client_unref(struct legacy_client *client) noexcept {
    if (--client->references == 0) {
        wl_list_remove(&client->link);
        delete client;
    }
}

static void frame_finish(struct legacy_frame *frame) noexcept {
    if (frame->job) {
        frame->job->frame = nullptr;
        if (frame->job->completion_fd < 0) {
            job_finish(frame->job); // Waiting for acquire; no draw was issued.
        }
    }
    if (frame->target) {
        if (frame->output) {
            frame->client->capture->observer->legacy_capture_active(frame->output, false);
        }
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
    if (job->watch) {
        wl_event_source_remove(job->watch);
    }
    if (job->timeout) {
        wl_event_source_remove(job->timeout);
    }
    while (job->acquire_count) {
        close(job->acquires[--job->acquire_count]);
    }
    if (job->completion_fd >= 0) {
        close(job->completion_fd);
    }
    wlr_buffer_unlock(job->source);
    wlr_buffer_unlock(job->target);
    wl_list_remove(&job->link);
    delete job;
}

static void drain_submission(int fd) noexcept {
    // Used only on shutdown or event-source allocation failure. This is our
    // own draw fence, never an untrusted client acquire or an absent point.
    pollfd fence{.fd = fd, .events = POLLIN, .revents = 0};
    for (;;) {
        if (poll(&fence, 1, -1) == 1 && (fence.revents & POLLIN)) {
            return;
        }
        // A poll failure (e.g. kernel memory pressure) is not retirement.
        // This FD remains owned by the job, so we can also query it directly.
        sync_file_info info{};
        if (drmIoctl(fd, SYNC_IOC_FILE_INFO, &info) == 0 && info.status != 0) {
            return;
        }
        usleep(1000);
    }
}

void LegacyCaptureDeleter::operator()(LegacyCaptureState *capture) const noexcept {
    if (!capture) {
        return;
    }
    struct dma_job *job, *next_job;
    wl_list_for_each_safe(job, next_job, &capture->jobs, link) {
        if (job->completion_fd >= 0) {
            drain_submission(job->completion_fd);
        }
        if (job->frame) {
            job->frame->job = nullptr;
        }
        job_finish(job);
    }
    struct legacy_frame *frame, *next;
    wl_list_for_each_safe(frame, next, &capture->frames, link) {
        frame_fail(frame);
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
            if (frame->job && frame->job->completion_fd >= 0) {
                // Return the output lock now, but signal failure and release
                // the target only when this submitted write has retired.
                frame->job->success = false;
                capture->observer->legacy_capture_active(output, false);
                frame->output = nullptr;
                frame->dmabuf_format = nullptr;
            } else {
                frame_fail(frame);
            }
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

static void retire_job(struct dma_job *job, bool success) noexcept {
    if (job->frame) {
        job->frame->job = nullptr;
        if (success) {
            frame_ready(job->frame);
        } else {
            frame_fail(job->frame);
        }
    }
    job_finish(job);
}

static int dma_complete(int fd, uint32_t mask, void *data) noexcept {
    auto *job = static_cast<dma_job *>(data);
    if (!(mask & WL_EVENT_READABLE)) {
        drain_submission(fd);
    }
    // Readability means terminal, not successful: negative fence status
    // (e.g. a GPU reset) must never result in a ready event.
    retire_job(job, capture_sync_file_status(fd) == 1 && job->success);
    return 0;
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

static bool collect_acquires(struct dma_job *job, struct wlr_buffer *buffer,
                             uint32_t access) noexcept {
    struct wlr_dmabuf_attributes dma;
    if (!wlr_buffer_get_dmabuf(buffer, &dma)) {
        return false;
    }
    for (int plane = 0; plane < dma.n_planes; ++plane) {
        dma_buf_export_sync_file fence{.flags = access, .fd = -1};
        if (drmIoctl(dma.fd[plane], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &fence) < 0) {
            return false;
        }
        const int status = capture_sync_file_status(fence.fd);
        if (status == 0) {
            job->acquires[job->acquire_count++] = fence.fd;
        } else {
            close(fence.fd);
            if (status != 1) {
                return false;
            }
        }
    }
    return true;
}

static int continue_acquire(int, uint32_t, void *data) noexcept;

static int acquire_timeout(void *data) noexcept {
    retire_job(static_cast<dma_job *>(data), false);
    return 0;
}

static void advance_job(struct dma_job *job) noexcept {
    while (job->acquire_count) {
        const int fd = job->acquires[job->acquire_count - 1];
        const int status = capture_sync_file_status(fd);
        if (status == 0) {
            job->watch =
                wl_event_loop_add_fd(job->loop, fd, WL_EVENT_READABLE, continue_acquire, job);
            if (!job->watch) {
                retire_job(job, false);
            }
            return;
        }
        close(fd);
        --job->acquire_count;
        if (status != 1) {
            retire_job(job, false);
            return;
        }
    }
    if (job->timeout) {
        wl_event_source_remove(job->timeout);
        job->timeout = nullptr;
    }
    auto result =
        submit_legacy_dma(job->frame->output->renderer, job->source, job->target, job->frame->box);
    job->completion_fd = result.fence_fd;
    if (job->completion_fd < 0) {
        retire_job(job, false); // No work or a synchronously drained failed submission.
        return;
    }
    // Some drivers don't publish implicit fences. Preserve ordering for
    // external users as well as holding our own locks until terminal status.
    const bool target_fenced = publish_fence(job->target, DMA_BUF_SYNC_WRITE, result.fence_fd);
    const bool source_fenced = publish_fence(job->source, DMA_BUF_SYNC_READ, result.fence_fd);
    job->success = result.success && target_fenced && source_fenced;
    job->watch =
        wl_event_loop_add_fd(job->loop, result.fence_fd, WL_EVENT_READABLE, dma_complete, job);
    if (!job->watch) {
        drain_submission(result.fence_fd);
        retire_job(job, false);
    }
}

static int continue_acquire(int, uint32_t, void *data) noexcept {
    auto *job = static_cast<dma_job *>(data);
    wl_event_source_remove(job->watch);
    job->watch = nullptr;
    advance_job(job);
    return 0;
}

static void render_to_dmabuf(struct legacy_frame *frame, struct wlr_buffer *primary,
                             struct wlr_buffer *source) noexcept {
    auto *capture = frame->client->capture;
    // A slow/cancelled client must not pin the output's entire swapchain.
    int on_output = 0;
    struct dma_job *pending;
    wl_list_for_each(pending, &capture->jobs, link) {
        on_output += pending->output_id == reinterpret_cast<uintptr_t>(frame->output);
    }
    if (on_output >= WLR_SWAPCHAIN_CAP - 2 || wl_list_length(&capture->jobs) >= 16) {
        frame_fail(frame);
        return;
    }
    auto *job = new (std::nothrow) dma_job{};
    if (!job) {
        frame_fail(frame);
        return;
    }
    job->frame = frame;
    frame->job = job;
    job->loop = frame->output->event_loop;
    job->source = wlr_buffer_lock(source);
    job->target = wlr_buffer_lock(frame->target);
    job->output_id = reinterpret_cast<uintptr_t>(frame->output);
    wl_list_insert(&capture->jobs, &job->link);
    if (!collect_acquires(job, job->target, DMA_BUF_SYNC_WRITE) ||
        !collect_acquires(job, source, DMA_BUF_SYNC_READ) ||
        (source != primary && !collect_acquires(job, primary, DMA_BUF_SYNC_READ))) {
        retire_job(job, false);
        return;
    }
    if (job->acquire_count) {
        // A client-controlled reader can remain unsignalled indefinitely.
        // Expire before drawing rather than pinning an output buffer forever.
        job->timeout = wl_event_loop_add_timer(job->loop, acquire_timeout, job);
        if (!job->timeout || wl_event_source_timer_update(job->timeout, 1000) < 0) {
            retire_job(job, false);
            return;
        }
    }
    advance_job(job);
}

static bool copy_shm(struct legacy_frame *frame, struct wlr_buffer *source) noexcept {
    auto *texture = wlr_texture_from_buffer(frame->output->renderer, source);
    if (!texture) {
        return false;
    }
    const bool copied = read_pixels(frame, texture);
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
        const auto &box = frame->box;
        if (!source || box.x < 0 || box.y < 0 || box.x > source->width - box.width ||
            box.y > source->height - box.height) {
            frame_fail(frame);
            continue;
        }
        frame->presented = when;
        frame->cursor = stamp;
        frame->revision = content_revision;
        if (frame->dma_copy) {
            render_to_dmabuf(frame, buffer, source);
        } else if (copy_shm(frame, source)) {
            frame_ready(frame);
        } else {
            frame_fail(frame);
        }
    }
}

} // namespace seaside
