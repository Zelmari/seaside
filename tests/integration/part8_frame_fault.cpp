#include "part8_frame_fault.hpp"
#include "part3_bridge.hpp"
#include "wlr_compat.hpp"

extern "C" {
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_output.h>
}

static struct wlr_output *reject_next;
static unsigned reject_count;
struct part8_async_model part8_async;

extern "C" bool __real_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state);

static bool commit_async_model(struct wlr_output *output, const struct wlr_output_state *state) {
    struct part8_async_model &model = part8_async;
    model.attempts++;
    // Accept the VRR or gamma change the headless backend cannot model.
    struct wlr_output_state accepted = *state;
    accepted.committed &=
        ~(WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED | WLR_OUTPUT_STATE_COLOR_TRANSFORM);
    if (state->tearing_page_flip) {
        model.async_attempts++;
        if (model.reject_all || model.cursor_dirty || model.reject_next) {
            model.reject_next -= model.reject_next ? 1 : 0;
            model.rejected++;
            return false;
        }
        accepted.tearing_page_flip = false;
    } else if (model.reject_sync_next) {
        model.reject_sync_next--;
        return false;
    }
    if (!__real_wlr_output_commit_state(output, &accepted)) {
        return false;
    }
    model.cursor_dirty = false;
    model.presented++;
    model.async_presented += state->tearing_page_flip ? 1 : 0;
    return true;
}

extern "C" bool __wrap_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state) {
    if (output == reject_next && (state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        if (--reject_count == 0) {
            reject_next = nullptr;
        }
        return false;
    }
    if (output && output == part8_async.output && (state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        return commit_async_model(output, state);
    }
    return __real_wlr_output_commit_state(output, state);
}

void part8_reject_next_frame(struct wlr_output *output, unsigned count) {
    reject_next = output;
    reject_count = count;
    wlr_output_schedule_frame(output);
}

void part8_reject_frame_now(struct wlr_output *output) {
    part8_reject_next_frame(output);
    wlr_output_send_frame(output);
}
