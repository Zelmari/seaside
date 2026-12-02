#include "output_capture.hpp"

#include "automation_seat_visibility.hpp"

#include "legacy_capture.hpp"
#include "legacy_dma_copy.hpp"
#include "wlr_compat.hpp"
#include "workspace_launch.hpp"

#include "ext-image-capture-source-v1-server-protocol.h"

#include <algorithm>
#include <new>
#include <string.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <wayland-server-core.h>
extern "C" {
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>
}

namespace seaside {
namespace detail {

struct DisplayListener {
    wl_listener listener;
    OutputCaptureState *owner;
};

static_assert(std::is_standard_layout_v<DisplayListener>);

struct OutputCaptureState final : LegacyCaptureObserver {
    ~OutputCaptureState();
    const wlr_drm_format_set *legacy_capture_formats(wlr_output *output) const noexcept override;
    void legacy_capture_active(wlr_output *output, bool start) noexcept override;

    struct wl_display *display;
    struct wlr_renderer *dmabuf_renderer;
    struct wl_global *output_global;
    struct wlr_ext_image_copy_capture_manager_v1 *copy_manager;
    LegacyCapture legacy;
    struct wlr_output_layout *layout;
    struct wl_list output_resources;
    struct wl_list outputs;
    DisplayListener display_destroy;
    struct wl_listener new_session;
};

} // namespace detail

using detail::OutputCaptureState;

struct capture_output {
    OutputCaptureState *owner;
    struct wlr_output *output;
    struct wlr_ext_image_capture_source_v1 source;
    struct wlr_drm_format_set legacy_formats;
    struct wl_list link;
    struct wl_list sessions;
    struct wl_listener output_destroy;
    struct wl_listener output_commit;
    struct wl_listener output_present;
    struct wlr_buffer *pending_buffer;
    int pending_acquire_fd = -1;
    struct wlr_swapchain *cursor_swapchain;
    uint32_t pending_sequence;
    uint64_t content_revision;
    size_t active_sessions;
    size_t legacy_frames;
    bool creating_with_cursor;
    bool constraints_ready;
    bool pending_legacy_usable;
};

static void start_capture(wlr_ext_image_capture_source_v1 *source, bool with_cursor) noexcept;
static void stop_capture(wlr_ext_image_capture_source_v1 *source) noexcept;
static void request_frame(wlr_ext_image_capture_source_v1 *source, bool needs_frame) noexcept;
static void copy_frame(wlr_ext_image_capture_source_v1 *source,
                       wlr_ext_image_copy_capture_frame_v1 *client_frame,
                       wlr_ext_image_capture_source_v1_frame_event *event) noexcept;

static const struct wlr_ext_image_capture_source_v1_interface capture_impl = {
    .start = start_capture,
    .stop = stop_capture,
    .request_frame = request_frame,
    .copy_frame = copy_frame,
    .get_pointer_cursor = nullptr,
};

struct capture_session {
    struct wlr_ext_image_copy_capture_session_v1 *session;
    struct wl_list link;
    struct wl_listener destroy;
    bool with_cursor;
};

struct capture_frame {
    struct wlr_ext_image_capture_source_v1_frame_event base;
    struct wlr_buffer *buffer;
    struct timespec presented;
    struct wlr_buffer *cursor_composite;
};

static_assert(std::is_standard_layout_v<capture_output>);
static_assert(std::is_standard_layout_v<capture_session>);
static_assert(std::is_standard_layout_v<capture_frame>);

static void release_pending(struct capture_output *capture) noexcept {
    if (capture->pending_acquire_fd >= 0) {
        close(std::exchange(capture->pending_acquire_fd, -1));
    }
    wlr_buffer_unlock(capture->pending_buffer);
    capture->pending_buffer = nullptr;
}

static void release_composite(struct capture_output *capture) noexcept {
    wlr_swapchain_destroy(capture->cursor_swapchain);
    capture->cursor_swapchain = nullptr;
}

static bool active(const struct capture_output *capture) noexcept {
    return capture->active_sessions || capture->legacy_frames;
}

static void update_render_lock(struct capture_output *capture, bool was_active) noexcept {
    if (active(capture) != was_active) {
        wlr_output_lock_attach_render(capture->output, !was_active);
        if (was_active) {
            release_pending(capture);
            release_composite(capture);
        }
    }
}

static void start_capture(struct wlr_ext_image_capture_source_v1 *source,
                          bool with_cursor) noexcept {
    struct capture_output *capture = wl_container_of(source, capture, source);
    /* wlroots emits new_session synchronously after start, so its listener
     * can record the cursor option on the new session rather than the output. */
    capture->creating_with_cursor = with_cursor;
    bool was_active = active(capture);
    capture->active_sessions++;
    update_render_lock(capture, was_active);
}

static void stop_capture(struct wlr_ext_image_capture_source_v1 *source) noexcept {
    struct capture_output *capture = wl_container_of(source, capture, source);
    capture->active_sessions--;
    update_render_lock(capture, true);
}

static void request_frame(struct wlr_ext_image_capture_source_v1 *source,
                          bool needs_frame) noexcept {
    struct capture_output *capture = wl_container_of(source, capture, source);
    if (needs_frame && capture->output->enabled) {
        wlr_output_schedule_frame(capture->output);
    }
}

static void on_session_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct capture_session *session = wl_container_of(listener, session, destroy);
    wl_list_remove(&session->destroy.link);
    wl_list_remove(&session->link);
    delete session;
}

static void on_new_session(struct wl_listener *listener, void *data) noexcept {
    (void)listener;
    auto *session = static_cast<wlr_ext_image_copy_capture_session_v1 *>(data);
    if (session->source->impl != &capture_impl) {
        return;
    }
    struct capture_output *capture = wl_container_of(session->source, capture, source);
    auto *state = new (std::nothrow) capture_session{};
    if (!state) {
        wl_client_post_no_memory(wl_resource_get_client(session->resource));
        return;
    }
    state->session = session;
    state->with_cursor = capture->creating_with_cursor;
    state->destroy.notify = on_session_destroy;
    wl_signal_add(&session->events.destroy, &state->destroy);
    wl_list_insert(&capture->sessions, &state->link);
}

static bool composite_cursor(struct capture_output *capture, struct capture_frame *frame,
                             const struct wlr_output_cursor *cursor) noexcept {
    if (frame->cursor_composite) {
        return true;
    }
    struct wlr_output *output = capture->output;
    struct wlr_renderer *renderer = output->renderer;
    if (!capture->cursor_swapchain) {
        capture->cursor_swapchain =
            wlr_swapchain_create(output->allocator, frame->buffer->width, frame->buffer->height,
                                 &output->swapchain->format);
        if (!capture->cursor_swapchain) {
            return false;
        }
    }
    struct wlr_texture *background = wlr_texture_from_buffer(renderer, frame->buffer);
    if (!background) {
        return false;
    }
    auto *composite = wlr_swapchain_acquire(capture->cursor_swapchain);
    auto *pass = composite ? wlr_renderer_begin_buffer_pass(renderer, composite, nullptr) : nullptr;
    if (!pass) {
        wlr_buffer_unlock(composite);
        wlr_texture_destroy(background);
        return false;
    }

    wlr_render_texture_options background_options{};
    background_options.texture = background;
    background_options.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_texture(pass, &background_options);

    int width, height;
    wlr_output_transformed_resolution(output, &width, &height);
    struct wlr_box box = {
        .x = (int)(cursor->x - cursor->hotspot_x),
        .y = (int)(cursor->y - cursor->hotspot_y),
        .width = (int)cursor->width,
        .height = (int)cursor->height,
    };
    wlr_box_transform(&box, &box, wlr_output_transform_invert(output->transform), width, height);
    /* Render the hardware sprite into a separate capture buffer. The scanout
     * buffer and the display's hardware plane are untouched by the stream. */
    wlr_render_texture_options cursor_options{};
    cursor_options.texture = cursor->texture;
    cursor_options.src_box = cursor->src_box;
    cursor_options.dst_box = box;
    cursor_options.transform = output->transform;
    wlr_render_pass_add_texture(pass, &cursor_options);
    if (wlr_render_pass_submit(pass)) {
        frame->cursor_composite = composite;
    } else {
        wlr_buffer_unlock(composite);
    }
    wlr_texture_destroy(background);
    return frame->cursor_composite != nullptr;
}

static void copy_frame(struct wlr_ext_image_capture_source_v1 *source,
                       struct wlr_ext_image_copy_capture_frame_v1 *client_frame,
                       struct wlr_ext_image_capture_source_v1_frame_event *event) noexcept {
    struct capture_output *capture = wl_container_of(source, capture, source);
    struct capture_frame *frame = wl_container_of(event, frame, base);
    struct wlr_output *output = capture->output;
    struct capture_session *state;
    wl_list_for_each(state, &capture->sessions, link) {
        if (state->session->frame != client_frame) {
            continue;
        }
        struct wlr_buffer *buffer = frame->buffer;
        const struct wlr_output_cursor *cursor = output->hardware_cursor;
        if (state->with_cursor && cursor && cursor->enabled && cursor->visible && cursor->texture) {
            if (!composite_cursor(capture, frame, cursor)) {
                break;
            }
            buffer = frame->cursor_composite;
        }
        if (wlr_ext_image_copy_capture_frame_v1_copy_buffer(client_frame, buffer,
                                                            output->renderer)) {
            wlr_ext_image_copy_capture_frame_v1_ready(client_frame, output->transform,
                                                      &frame->presented);
        }
        return;
    }
    wlr_ext_image_copy_capture_frame_v1_fail(
        client_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
}

static bool update_constraints(struct capture_output *capture) noexcept {
    struct wlr_output *output = capture->output;
    wlr_drm_format_set_finish(&capture->legacy_formats);
    if (!wlr_output_configure_primary_swapchain(output, nullptr, &output->swapchain) ||
        !wlr_ext_image_capture_source_v1_set_constraints_from_swapchain(
            &capture->source, output->swapchain, output->renderer)) {
        return false;
    }
    // Screencopy v3 sends one fourcc, not a device or a modifier list.
    // Its client allocates against linux-dmabuf's default feedback. Only
    // offer pairs both importable on that device and writable for this source.
    if (output->renderer == capture->owner->dmabuf_renderer && capture->source.dmabuf_device &&
        legacy_dma_renderer_supported(output->renderer) &&
        (output->renderer->render_buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
        const auto *formats =
            wlr_renderer_get_texture_formats(output->renderer, WLR_BUFFER_CAP_DMABUF);
        if (formats) {
            wlr_drm_format_set_intersect(&capture->legacy_formats, &capture->source.dmabuf_formats,
                                         formats);
        }
    }
    return capture->source.shm_formats_len || capture->source.dmabuf_formats.len;
}

static void on_output_commit(struct wl_listener *listener, void *data) noexcept {
    struct capture_output *capture = wl_container_of(listener, capture, output_commit);
    const auto *event = static_cast<const wlr_output_event_commit *>(data);
    const uint32_t flags = event->state->committed;
    if (!capture->output->enabled ||
        (flags &
         (WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_RENDER_FORMAT |
          WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM))) {
        release_pending(capture);
        legacy_capture_output_lost(capture->owner->legacy.get(), capture->output);
    }
    if (!capture->output->enabled) {
        release_pending(capture);
        release_composite(capture);
        // DPMS leaves the logical output and its capture sessions alive. Release
        // transient buffers and refresh the advertised constraints on wake.
        capture->constraints_ready = false;
        return;
    }
    if (event->state->committed &
        (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_RENDER_FORMAT | WLR_OUTPUT_STATE_ENABLED)) {
        release_pending(capture);
        release_composite(capture);
        capture->constraints_ready = update_constraints(capture);
        if (!capture->constraints_ready) {
            /* A session cannot recover with dimensions or formats we can no
             * longer deliver. Its client may open a new one once they return. */
            wlr_ext_image_capture_source_v1_finish(&capture->source);
            wlr_ext_image_capture_source_v1_init(&capture->source, &capture_impl);
        }
    }
    if ((flags & WLR_OUTPUT_STATE_BUFFER) &&
        (!(flags & WLR_OUTPUT_STATE_DAMAGE) || pixman_region32_not_empty(&event->state->damage))) {
        capture->content_revision++;
    }
    if (active(capture) && (flags & WLR_OUTPUT_STATE_BUFFER)) {
        release_pending(capture);
        capture->pending_buffer = wlr_buffer_lock(event->state->buffer);
        capture->pending_sequence = capture->output->commit_seq;
        const auto &src = event->state->buffer_src_box;
        const auto &dst = event->state->buffer_dst_box;
        const int width = capture->output->width, height = capture->output->height;
        capture->pending_legacy_usable =
            event->state->buffer->width == width && event->state->buffer->height == height &&
            src.x == 0 && src.y == 0 &&
            ((src.width == 0 && src.height == 0) || (src.width == width && src.height == height)) &&
            dst.x == 0 && dst.y == 0 &&
            ((dst.width == 0 && dst.height == 0) || (dst.width == width && dst.height == height));
        if (event->state->wait_timeline) {
            // Snapshot this commit's actual acquire fence. A later export
            // after presentation may see a timeline which has already advanced.
            if (capture->legacy_frames && capture->pending_legacy_usable) {
                capture->pending_acquire_fd = wlr_drm_syncobj_timeline_export_sync_file(
                    event->state->wait_timeline, event->state->wait_point);
            }
            capture->pending_legacy_usable &= capture->pending_acquire_fd >= 0;
        }
    }
}

static void on_output_present(struct wl_listener *listener, void *data) noexcept {
    struct capture_output *capture = wl_container_of(listener, capture, output_present);
    const auto *event = static_cast<const wlr_output_event_present *>(data);
    if (!capture->pending_buffer || capture->pending_sequence != event->commit_seq) {
        return;
    }
    struct wlr_buffer *buffer = capture->pending_buffer;
    capture->pending_buffer = nullptr;
    bool source_ready = capture->pending_legacy_usable;
    if (capture->pending_acquire_fd >= 0) {
        source_ready &= capture_sync_file_status(capture->pending_acquire_fd) == 1;
        close(std::exchange(capture->pending_acquire_fd, -1));
    }
    if (event->presented && capture->output->enabled) {
        /* Wait for presentation because the primary buffer can have an
         * explicit render fence at commit time. The capture clients share
         * conservative full damage, including cursor-only changes. */
        pixman_region32_t damage;
        pixman_region32_init_rect(&damage, 0, 0, buffer->width, buffer->height);
        struct capture_frame frame = {
            .base = {.damage = &damage},
            .buffer = buffer,
            .presented = event->when,
            .cursor_composite = nullptr,
        };
        wl_signal_emit_mutable(&capture->source.events.frame, &frame.base);
        pixman_region32_fini(&damage);
        if (capture->legacy_frames && !source_ready) {
            legacy_capture_present(capture->owner->legacy.get(), capture->output, nullptr, nullptr,
                                   event->when, capture->content_revision);
        } else if (capture->legacy_frames) {
            struct wlr_buffer *with_cursor = buffer;
            const struct wlr_output_cursor *cursor = capture->output->hardware_cursor;
            if (cursor && cursor->enabled && cursor->visible && cursor->texture &&
                legacy_capture_wants_cursor(capture->owner->legacy.get(), capture->output)) {
                with_cursor =
                    composite_cursor(capture, &frame, cursor) ? frame.cursor_composite : nullptr;
            }
            legacy_capture_present(capture->owner->legacy.get(), capture->output, buffer,
                                   with_cursor, event->when, capture->content_revision);
        }
        wlr_buffer_unlock(frame.cursor_composite);
    } else if (capture->output->enabled) {
        wlr_output_schedule_frame(capture->output);
    }
    wlr_buffer_unlock(buffer);
}

static struct capture_output *find_output(const OutputCaptureState *capture,
                                          const struct wlr_output *output) noexcept {
    if (capture && output) {
        struct capture_output *candidate;
        wl_list_for_each(candidate, &capture->outputs, link) {
            if (candidate->output == output) {
                return candidate;
            }
        }
    }
    return nullptr;
}

const wlr_drm_format_set *
OutputCaptureState::legacy_capture_formats(wlr_output *output) const noexcept {
    const auto *target = find_output(this, output);
    return target && output->enabled && target->constraints_ready ? &target->legacy_formats
                                                                  : nullptr;
}

void OutputCaptureState::legacy_capture_active(wlr_output *output, bool start) noexcept {
    auto *target = find_output(this, output);
    if (!target) {
        return;
    }
    const bool was_active = active(target);
    if (start) {
        target->legacy_frames++;
        wlr_output_schedule_frame(output);
    } else {
        target->legacy_frames--;
    }
    update_render_lock(target, was_active);
}

void OutputCapture::cursor_changed() noexcept {
    const auto *capture = state_.get();
    if (!capture) {
        return;
    }
    struct capture_output *target;
    wl_list_for_each(target, &capture->outputs, link) {
        bool wants_cursor = legacy_capture_wants_cursor(capture->legacy.get(), target->output);
        const struct capture_session *session;
        wl_list_for_each(session, &target->sessions, link) {
            wants_cursor |= session->with_cursor && session->session->frame &&
                            session->session->frame->capturing;
        }
        if (wants_cursor && target->output->enabled) {
            wlr_output_schedule_frame(target->output);
        }
    }
}

static void detach_output(struct capture_output *capture) noexcept {
    /* Finishing the source invalidates descriptors and stops sessions while
     * the output and its render lock are still valid. */
    wlr_ext_image_capture_source_v1_finish(&capture->source);
    legacy_capture_output_lost(capture->owner->legacy.get(), capture->output);
    wlr_drm_format_set_finish(&capture->legacy_formats);
    release_pending(capture);
    release_composite(capture);
    wl_list_remove(&capture->output_destroy.link);
    wl_list_remove(&capture->output_commit.link);
    wl_list_remove(&capture->output_present.link);
    wl_list_remove(&capture->link);
    wlr_output_layout_remove(capture->owner->layout, capture->output);
    delete capture;
}

static void on_output_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct capture_output *capture = wl_container_of(listener, capture, output_destroy);
    detach_output(capture);
}

void OutputCapture::remove_output(wlr_output *output) noexcept {
    struct capture_output *target = find_output(state_.get(), output);
    if (target) {
        detach_output(target);
    }
}

bool OutputCapture::add_output(wlr_output *output, int x, int y) noexcept {
    auto *capture = state_.get();
    if (!capture || !capture->display || !output || !output->enabled || !output->renderer ||
        !output->allocator) {
        return false;
    }
    if (find_output(capture, output)) {
        return position(output, x, y);
    }
    auto *target = new (std::nothrow) capture_output{};
    if (!target) {
        return false;
    }
    target->owner = capture;
    target->output = output;
    target->output_destroy.notify = on_output_destroy;
    target->output_commit.notify = on_output_commit;
    target->output_present.notify = on_output_present;
    wl_list_init(&target->sessions);
    wl_list_insert(&capture->outputs, &target->link);
    wlr_ext_image_capture_source_v1_init(&target->source, &capture_impl);
    wl_signal_add(&output->events.destroy, &target->output_destroy);
    wl_signal_add(&output->events.present, &target->output_present);
    wl_signal_add(&output->events.commit, &target->output_commit);
    target->constraints_ready = update_constraints(target);
    if (!target->constraints_ready || !wlr_output_layout_add(capture->layout, output, x, y) ||
        !output->global) {
        detach_output(target);
        return false;
    }
    return true;
}

bool OutputCapture::position(wlr_output *output, int x, int y) noexcept {
    return find_output(state_.get(), output) && wlr_output_layout_add(state_->layout, output, x, y);
}

static void handle_create_source(struct wl_client *client, struct wl_resource *resource,
                                 uint32_t id, struct wl_resource *output_resource) noexcept {
    auto *capture = static_cast<OutputCaptureState *>(wl_resource_get_user_data(resource));
    struct capture_output *target = find_output(capture, wlr_output_from_resource(output_resource));
    struct wlr_ext_image_capture_source_v1 *source = nullptr;
    if (target && target->constraints_ready && target->output->enabled) {
        source = &target->source;
    }
    (void)wlr_ext_image_capture_source_v1_create_resource(source, client, id);
}

static void handle_destroy(struct wl_client *client, struct wl_resource *resource) noexcept {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct ext_output_image_capture_source_manager_v1_interface output_manager_impl = {
    .create_source = handle_create_source,
    .destroy = handle_destroy,
};

static void on_output_resource_destroy(struct wl_resource *resource) noexcept {
    wl_list_remove(wl_resource_get_link(resource));
}

static void bind_output_manager(struct wl_client *client, void *data, uint32_t version,
                                uint32_t id) noexcept {
    auto *capture = static_cast<OutputCaptureState *>(data);
    struct wl_resource *resource = wl_resource_create(
        client, &ext_output_image_capture_source_manager_v1_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &output_manager_impl, capture,
                                   on_output_resource_destroy);
    wl_list_insert(&capture->output_resources, wl_resource_get_link(resource));
}

static void detach_display(OutputCaptureState *capture) noexcept {
    if (!capture->display) {
        return;
    }
    struct capture_output *output, *next;
    wl_list_for_each_safe(output, next, &capture->outputs, link) {
        detach_output(output);
    }
    capture->legacy.reset();
    wl_list_remove(&capture->display_destroy.listener.link);
    if (capture->copy_manager) {
        wl_list_remove(&capture->new_session.link);
        capture->copy_manager = nullptr;
    }
    if (capture->output_global) {
        wl_global_destroy(capture->output_global);
        capture->output_global = nullptr;
    }
    struct wl_resource *resource, *tmp;
    wl_resource_for_each_safe(resource, tmp, &capture->output_resources) {
        wl_resource_set_user_data(resource, nullptr);
        wl_list_remove(wl_resource_get_link(resource));
        wl_list_init(wl_resource_get_link(resource));
    }
    capture->display = nullptr;
}

static void on_display_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    detail::DisplayListener *source = wl_container_of(listener, source, listener);
    detach_display(source->owner);
}

static bool session_global_visible(const struct wl_client *client, const struct wl_global *global,
                                   void *data) noexcept {
    (void)data;
    if (const auto visible = AutomationSeatVisibility::visible(client, global)) {
        return *visible;
    }
    const char *interface = wl_global_get_interface(global)->name;
    if (workspace_client(client)) {
        constexpr std::string_view ordinary_app_globals[]{
            "wl_compositor",
            "wl_subcompositor",
            "wl_shm",
            "wl_output",
            "wl_seat",
            // Ordinary selection requests still require a serial from that seat.
            "wl_data_device_manager",
            "wp_presentation",
            "wp_viewporter",
            "wp_fractional_scale_manager_v1",
            "wp_cursor_shape_manager_v1",
            "wp_single_pixel_buffer_manager_v1",
            "xdg_wm_base",
            "xdg_toplevel_icon_manager_v1",
            "zxdg_decoration_manager_v1",
            "zxdg_output_manager_v1",
            "zwp_linux_dmabuf_v1",
            "zwp_relative_pointer_manager_v1",
            "zwp_pointer_constraints_v1",
            "zwp_text_input_manager_v3",
        };
        return std::ranges::find(ordinary_app_globals, std::string_view(interface)) !=
               std::end(ordinary_app_globals);
    }
    if (strcmp(interface, "ext_image_copy_capture_manager_v1") != 0 &&
        strcmp(interface, "ext_output_image_capture_source_manager_v1") != 0 &&
        strcmp(interface, "ext_foreign_toplevel_image_capture_source_manager_v1") != 0 &&
        strcmp(interface, "ext_foreign_toplevel_list_v1") != 0 &&
        strcmp(interface, "zwlr_screencopy_manager_v1") != 0 &&
        strcmp(interface, "ext_data_control_manager_v1") != 0 &&
        strcmp(interface, "zwlr_data_control_manager_v1") != 0 &&
        strcmp(interface, "zwp_input_method_manager_v2") != 0 &&
        strcmp(interface, "zwp_virtual_keyboard_manager_v1") != 0) {
        return true;
    }
    uid_t uid;
    wl_client_get_credentials(client, nullptr, &uid, nullptr);
    return uid == geteuid();
}

OutputCaptureState::~OutputCaptureState() {
    detach_display(this);
}

OutputCapture::OutputCapture(std::unique_ptr<OutputCaptureState> state) noexcept
    : state_(std::move(state)) {}

OutputCapture::~OutputCapture() = default;
OutputCapture::OutputCapture(OutputCapture &&) noexcept = default;
OutputCapture &OutputCapture::operator=(OutputCapture &&) noexcept = default;

std::expected<OutputCapture, OutputCaptureError>
OutputCapture::create(wl_display *display, wlr_renderer *dmabuf_renderer) noexcept {
    if (!display) {
        return std::unexpected(OutputCaptureError::invalid_display);
    }
    auto capture = std::unique_ptr<OutputCaptureState>(new (std::nothrow) OutputCaptureState{});
    if (!capture) {
        return std::unexpected(OutputCaptureError::allocation);
    }
    capture->display = display;
    capture->dmabuf_renderer = dmabuf_renderer;
    // Privileged session protocols share the local session's UID boundary.
    wl_display_set_global_filter(display, session_global_visible, nullptr);
    capture->display_destroy = {.listener = {.link = {}, .notify = on_display_destroy},
                                .owner = capture.get()};
    capture->new_session.notify = on_new_session;
    wl_list_init(&capture->output_resources);
    wl_list_init(&capture->outputs);
    // Remove the new_session listener before wlroots destroys its manager.
    wl_display_add_destroy_listener(display, &capture->display_destroy.listener);
    // The layout and xdg-output manager share the display lifetime. Keeping
    // them alive through output removal also keeps existing client bindings.
    capture->layout = wlr_output_layout_create(display);
    if (!capture->layout || !wlr_xdg_output_manager_v1_create(display, capture->layout)) {
        wlr_output_layout_destroy(capture->layout);
        return std::unexpected(OutputCaptureError::layout_creation);
    }
    capture->output_global =
        wl_global_create(display, &ext_output_image_capture_source_manager_v1_interface, 1,
                         capture.get(), bind_output_manager);
    if (!capture->output_global) {
        return std::unexpected(OutputCaptureError::source_manager_creation);
    }
    capture->copy_manager = wlr_ext_image_copy_capture_manager_v1_create(display, 1);
    if (!capture->copy_manager) {
        return std::unexpected(OutputCaptureError::copy_manager_creation);
    }
    wl_signal_add(&capture->copy_manager->events.new_session, &capture->new_session);
    capture->legacy = create_legacy_capture(display, *capture);
    if (!capture->legacy) {
        return std::unexpected(OutputCaptureError::legacy_manager_creation);
    }
    return OutputCapture(std::move(capture));
}

wlr_ext_image_copy_capture_manager_v1 *OutputCapture::copy_manager() const noexcept {
    return state_ ? state_->copy_manager : nullptr;
}

struct client_bindings {
    const OutputCaptureState *capture;
    bool shm;
    bool awaiting_output;
    bool output_manager;
    bool copy_manager;
};

static enum wl_iterator_result check_resource(struct wl_resource *resource, void *data) noexcept {
    auto *bindings = static_cast<client_bindings *>(data);
    const char *name = wl_resource_get_class(resource);
    if (strcmp(name, wl_shm_interface.name) == 0) {
        bindings->shm = true;
    } else if (strcmp(name, wl_output_interface.name) == 0) {
        struct capture_output *target =
            find_output(bindings->capture, wlr_output_from_resource(resource));
        if (target && target->constraints_ready && target->output->enabled) {
            bindings->awaiting_output = false;
        }
    } else if (wl_resource_instance_of(resource,
                                       &ext_output_image_capture_source_manager_v1_interface,
                                       &output_manager_impl)) {
        bindings->output_manager |= wl_resource_get_user_data(resource) == bindings->capture;
    } else if (strcmp(name, "ext_image_copy_capture_manager_v1") == 0) {
        bindings->copy_manager |=
            wl_resource_get_user_data(resource) == bindings->capture->copy_manager;
    }
    return bindings->shm && !bindings->awaiting_output && bindings->output_manager &&
                   bindings->copy_manager
               ? WL_ITERATOR_STOP
               : WL_ITERATOR_CONTINUE;
}

bool OutputCapture::client_ready(pid_t pid, uid_t uid) const noexcept {
    const auto *capture = state_.get();
    if (!capture || !capture->display || pid <= 0) {
        return false;
    }
    // The protocol managers are available before the first monitor or when all
    // monitors are asleep. Require a usable monitor binding whenever one can
    // exist, and always verify the manager bindings on this Wayland server.
    bool output_enabled = false;
    struct capture_output *target;
    wl_list_for_each(target, &capture->outputs, link) {
        output_enabled |= target->output->enabled;
    }
    struct wl_client *client;
    wl_client_for_each(client, wl_display_get_client_list(capture->display)) {
        pid_t client_pid;
        uid_t client_uid;
        wl_client_get_credentials(client, &client_pid, &client_uid, nullptr);
        if (client_pid == pid && client_uid == uid) {
            client_bindings bindings{};
            bindings.capture = capture;
            bindings.awaiting_output = output_enabled;
            wl_client_for_each_resource(client, check_resource, &bindings);
            if (bindings.shm && !bindings.awaiting_output && bindings.output_manager &&
                bindings.copy_manager) {
                return true;
            }
        }
    }
    return false;
}

} // namespace seaside
