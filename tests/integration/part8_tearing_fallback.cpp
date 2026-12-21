// Tearing survives rejected asynchronous commits: the frame falls back to a
// synchronized commit of the same buffer, async resumes after a transient
// rejection and backs off after repeated clean ones.
#include "scene_bridge.hpp"
#include "tearing_fixture.hpp"
#include "wlr_compat.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern "C" {
#include <wlr/types/wlr_output.h>
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "tearing fallback check failed at %d: %s\n", __LINE__, #condition);    \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr uint64_t MS = 1000000;

const char *reason(TearingFixture &fixture) {
    const char *text =
        seaside_scene_get_render_status(fixture.scene(), fixture.output()).tearing_reason;
    return text ? text : "";
}

bool present(TearingFixture &fixture, TearingFixture::Frame *frame) {
    TearingFixture::advance_clock(MS);
    return fixture.present(frame);
}

// Present one frame; return whether async was attempted and the outcome.
bool attempt(TearingFixture &fixture, bool *tried, TearingFixture::Frame *frame) {
    const unsigned before = part8_async.async_attempts;
    CHECK(present(fixture, frame));
    *tried = part8_async.async_attempts != before;
    return true;
}

bool check_same_frame_fallback() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    CHECK(present(*fixture, &frame) && frame.async);
    const auto failed = seaside_scene_get_snapshot(fixture->scene()).failed_frames;
    const unsigned attempts = part8_async.attempts;
    part8_async.reject_next = 1;
    CHECK(present(*fixture, &frame));
    // Two commits of one build: the rejected async one and its fallback.
    CHECK(!frame.async && frame.builds == 1 && !frame.late);
    CHECK(part8_async.attempts == attempts + 2 && part8_async.rejected == 1);
    CHECK(seaside_scene_get_snapshot(fixture->scene()).failed_frames == failed);
    CHECK(strcmp(reason(*fixture), "backend rejected asynchronous presentation") == 0);
    // A transient rejection does not stop tearing.
    CHECK(present(*fixture, &frame) && frame.async && frame.builds == 1);
    CHECK(*reason(*fixture) == '\0');
    return true;
}

bool check_backoff() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    bool tried = false;
    part8_async.reject_all = true;
    // The first attempt after a candidate change is taken as transient.
    CHECK(fixture->reset_candidate());
    // Then three clean rejections, all presented in the same frame.
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(attempt(*fixture, &tried, &frame) && tried && frame.builds == 1 && !frame.late);
    }
    // Then retries at 250 ms, doubling to 8 s and capped there.
    for (const uint64_t backoff : {250, 500, 1000, 2000, 4000, 8000, 8000}) {
        CHECK(attempt(*fixture, &tried, &frame) && !tried && !frame.late);
        CHECK(strstr(reason(*fixture), "back-off"));
        TearingFixture::advance_clock((backoff - 3) * MS);
        CHECK(attempt(*fixture, &tried, &frame) && !tried);
        TearingFixture::advance_clock(2 * MS);
        CHECK(attempt(*fixture, &tried, &frame) && tried && !frame.async);
    }
    // Success resets the back-off: three clean failures before 250 ms again.
    part8_async.reject_all = false;
    TearingFixture::advance_clock(8000 * MS);
    CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
    CHECK(*reason(*fixture) == '\0');
    part8_async.reject_all = true;
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(attempt(*fixture, &tried, &frame) && tried);
    }
    CHECK(attempt(*fixture, &tried, &frame) && !tried);
    TearingFixture::advance_clock(250 * MS);
    CHECK(attempt(*fixture, &tried, &frame) && tried);
    // The capability is still reported; only this candidate is backing off.
    CHECK(seaside_scene_get_render_status(fixture->scene(), fixture->output()).tearing ==
          SEASIDE_OUTPUT_SUPPORTED);
    return true;
}

bool check_cursor_frames() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    bool tried = false;
    CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
    CHECK(fixture->move_cursor() && attempt(*fixture, &tried, &frame) && !tried);
    CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
    CHECK(fixture->hide_cursor(true) && attempt(*fixture, &tried, &frame) && !tried);
    CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
    CHECK(part8_async.rejected == 0);
    return true;
}

bool check_synchronized_state() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    bool tried = false;
    for (const uint32_t field : {WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED,
                                 WLR_OUTPUT_STATE_COLOR_TRANSFORM, WLR_OUTPUT_STATE_MODE}) {
        TearingFixture::inject_state(field);
        CHECK(attempt(*fixture, &tried, &frame) && !tried && frame.builds == 1);
        TearingFixture::inject_state(0);
        CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
    }
    return true;
}

bool check_subsurface_hint() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    // The root's hint is now vsync; the subsurface asks for async.
    CHECK(fixture->add_async_subsurface() && present(*fixture, &frame) && frame.async);
    return true;
}

bool check_drag_icon() {
    auto fixture = TearingFixture::create();
    CHECK(fixture && fixture->add_output());
    TearingFixture::Frame frame{};
    // A drag icon on the other output leaves this one tearing.
    CHECK(fixture->show_drag_icon(68, 4) && present(*fixture, &frame) && frame.async);
    // One over this output still synchronizes it.
    CHECK(fixture->show_drag_icon(4, 4) && present(*fixture, &frame) && !frame.async);
    CHECK(fixture->hide_drag_icon() && present(*fixture, &frame) && frame.async);
    return true;
}

bool check_capability(bool atomic, bool atomic_cap, bool legacy_cap, bool expected) {
    TearingFixture::set_drm_caps(atomic, atomic_cap, legacy_cap);
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    const auto status = seaside_scene_get_render_status(fixture->scene(), fixture->output());
    CHECK((status.tearing == SEASIDE_OUTPUT_SUPPORTED) == expected);
    CHECK(expected ||
          (status.tearing == SEASIDE_OUTPUT_UNSUPPORTED && status.tearing_reason &&
           strcmp(status.tearing_reason, "backend has no asynchronous page flips") == 0));
    TearingFixture::Frame frame{};
    CHECK(present(*fixture, &frame) && frame.async == expected);
    CHECK(part8_async.rejected == 0);
    return true;
}

bool check_candidate_flaps() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    bool tried = false;
    part8_async.reject_all = true;
    CHECK(fixture->reset_candidate());
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(attempt(*fixture, &tried, &frame) && tried);
    }
    // Ten candidate changes over three seconds, as overlays or render locks
    // come and go. The back-off of 250, 500 and 1000 ms survives each change,
    // so only the frames after it runs out try again.
    const unsigned rejected = part8_async.rejected;
    for (unsigned flap = 0; flap < 10; ++flap) {
        TearingFixture::advance_clock(300 * MS);
        CHECK(fixture->reset_candidate() && present(*fixture, &frame) && !frame.late);
    }
    fprintf(stderr, "candidate flaps: %u rejections\n", part8_async.rejected - rejected);
    CHECK(part8_async.rejected - rejected <= 3);
    return true;
}

bool check_cursor_restored() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    bool tried = false;
    for (unsigned round = 0; round < 20; ++round) {
        CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
        // Replaced and restored between two frames: the plane still changed,
        // and the new texture may sit at the old address.
        CHECK(fixture->hide_cursor(true) && fixture->hide_cursor(false));
        CHECK(attempt(*fixture, &tried, &frame) && !tried);
    }
    CHECK(part8_async.rejected == 0);
    return true;
}

bool check_failed_fallback_not_charged() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    TearingFixture::Frame frame{};
    bool tried = false;
    // Compose every frame, so the failed commit's retry keeps the same
    // render path and buffer layout and cannot count as transient.
    seaside_scene_set_render_policy(fixture->scene(), false, SEASIDE_TEARING_CLIENT, false, 4500);
    wlr_output_lock_attach_render(fixture->output(), true);
    CHECK(present(*fixture, &frame) && frame.async);
    // Both commits of the first attempt fail; that is not the flip's fault.
    // The retry and the next frame are clean rejections.
    part8_async.reject_next = 3;
    part8_async.reject_sync_next = 1;
    CHECK(present(*fixture, &frame) && frame.builds == 2);
    CHECK(present(*fixture, &frame) && !frame.async);
    // Two clean failures so far: async is still tried and now succeeds.
    CHECK(attempt(*fixture, &tried, &frame) && tried && frame.async);
    wlr_output_lock_attach_render(fixture->output(), false);
    return true;
}

} // namespace

int main() {
    bool ok = true;
    ok &= check_same_frame_fallback();
    ok &= check_backoff();
    ok &= check_cursor_frames();
    ok &= check_synchronized_state();
    ok &= check_candidate_flaps();
    ok &= check_cursor_restored();
    ok &= check_failed_fallback_not_charged();
    ok &= check_subsurface_hint();
    ok &= check_drag_icon();
    // wlroots checks only the cap of the interface it uses.
    ok &= check_capability(true, false, true, false);
    ok &= check_capability(false, true, false, false);
    ok &= check_capability(true, true, false, true);
    ok &= check_capability(false, false, true, true);
    if (ok) {
        puts("tearing fallback PASS same-frame=yes backoff=250ms..8s cursor=sync state=sync "
             "subsurface-hint=yes drag-icon=per-output capability=interface");
    }
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
