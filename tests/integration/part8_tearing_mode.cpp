// The tearing mode: "off" never presents asynchronously, "client" does so
// when the fullscreen window asks, and "always" does so without the request
// unless the window shows video or photo content. A mode change applies to
// the next frame.
#include "content-type-v1-client-protocol.h"
#include "scene_bridge.hpp"
#include "tearing_fixture.hpp"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "tearing mode check failed at %d: %s\n", __LINE__, #condition);        \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr uint64_t MS = 1000000;
constexpr unsigned FRAMES = 20;

bool present(TearingFixture &fixture, TearingFixture::Frame *frame) {
    TearingFixture::advance_clock(MS);
    return fixture.present(frame);
}

// Present FRAMES frames and count the asynchronous ones and the attempts.
bool count(TearingFixture &fixture, unsigned *async, unsigned *attempts) {
    const unsigned first_attempts = part8_async.async_attempts;
    *async = 0;
    for (unsigned i = 0; i < FRAMES; ++i) {
        TearingFixture::Frame frame{};
        CHECK(present(fixture, &frame) && frame.builds == 1 && !frame.late);
        *async += frame.async ? 1 : 0;
    }
    *attempts = part8_async.async_attempts - first_attempts;
    return true;
}

// Apply a hint change: it is surface state and lands with the next commit.
bool hint(TearingFixture &fixture, bool async) {
    TearingFixture::Frame frame{};
    return fixture.set_async_hint(async) && present(fixture, &frame);
}

bool forced(TearingFixture &fixture) {
    return seaside_scene_get_render_status(fixture.scene(), fixture.output()).tearing_forced;
}

bool check_client() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    unsigned async = 0, attempts = 0;
    // The default is client: the hinted window tears and was not forced.
    CHECK(count(*fixture, &async, &attempts) && async == FRAMES && attempts == FRAMES);
    CHECK(!forced(*fixture));
    // Without the hint nothing is attempted.
    CHECK(hint(*fixture, false) && count(*fixture, &async, &attempts));
    CHECK(async == 0 && attempts == 0);
    // A video surface that asks for async is honoured, as before.
    CHECK(fixture->set_content_type(WP_CONTENT_TYPE_V1_TYPE_VIDEO) && hint(*fixture, true));
    CHECK(count(*fixture, &async, &attempts) && async == FRAMES);
    return true;
}

bool check_off() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    fixture->set_tearing_mode(SEASIDE_TEARING_OFF);
    unsigned async = 0, attempts = 0;
    // The window asks, and nothing is attempted.
    CHECK(count(*fixture, &async, &attempts) && async == 0 && attempts == 0);
    CHECK(fixture->set_content_type(WP_CONTENT_TYPE_V1_TYPE_GAME));
    CHECK(count(*fixture, &async, &attempts) && async == 0 && attempts == 0);
    return true;
}

bool check_always() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    fixture->set_tearing_mode(SEASIDE_TEARING_ALWAYS);
    CHECK(hint(*fixture, false));
    unsigned async = 0, attempts = 0;
    CHECK(count(*fixture, &async, &attempts) && async == FRAMES && attempts == FRAMES);
    CHECK(forced(*fixture));
    // A window that asks tears because it asked.
    CHECK(hint(*fixture, true) && count(*fixture, &async, &attempts) && async == FRAMES);
    CHECK(!forced(*fixture));
    return true;
}

bool check_content_type() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    fixture->set_tearing_mode(SEASIDE_TEARING_ALWAYS);
    CHECK(hint(*fixture, false));
    unsigned async = 0, attempts = 0;
    const struct {
        uint32_t type;
        bool tears;
    } cases[] = {
        {WP_CONTENT_TYPE_V1_TYPE_VIDEO, false},
        {WP_CONTENT_TYPE_V1_TYPE_GAME, true},
        {WP_CONTENT_TYPE_V1_TYPE_PHOTO, false},
        {WP_CONTENT_TYPE_V1_TYPE_NONE, true},
    };
    for (const auto &[type, tears] : cases) {
        TearingFixture::Frame frame{};
        CHECK(fixture->set_content_type(type) && present(*fixture, &frame));
        CHECK(count(*fixture, &async, &attempts));
        CHECK(async == (tears ? FRAMES : 0) && attempts == async);
    }
    // A video surface that asks for async still gets it.
    CHECK(fixture->set_content_type(WP_CONTENT_TYPE_V1_TYPE_VIDEO) && hint(*fixture, true));
    CHECK(count(*fixture, &async, &attempts) && async == FRAMES && !forced(*fixture));
    return true;
}

// The exclusion looks at the whole surface tree: a player may show its video
// on a subsurface of an unmarked root, as Wine and some toolkits do.
bool check_content_subsurface() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    fixture->set_tearing_mode(SEASIDE_TEARING_ALWAYS);
    CHECK(hint(*fixture, false));
    unsigned async = 0, attempts = 0;
    CHECK(count(*fixture, &async, &attempts) && async == FRAMES);
    TearingFixture::Frame frame{};
    CHECK(fixture->add_content_subsurface(WP_CONTENT_TYPE_V1_TYPE_VIDEO) &&
          present(*fixture, &frame));
    CHECK(count(*fixture, &async, &attempts) && async == 0 && attempts == 0);
    return true;
}

bool check_switch() {
    auto fixture = TearingFixture::create();
    CHECK(fixture);
    CHECK(hint(*fixture, false));
    TearingFixture::Frame frame{};
    CHECK(present(*fixture, &frame) && !frame.async);
    // Each change applies to the very next frame, with no output commit of
    // its own in between.
    const struct {
        enum seaside_tearing_mode mode;
        bool async;
    } steps[] = {
        {SEASIDE_TEARING_ALWAYS, true}, {SEASIDE_TEARING_OFF, false},
        {SEASIDE_TEARING_ALWAYS, true}, {SEASIDE_TEARING_CLIENT, false},
        {SEASIDE_TEARING_ALWAYS, true},
    };
    for (const auto &[mode, async] : steps) {
        const unsigned attempts = part8_async.attempts;
        fixture->set_tearing_mode(mode);
        CHECK(present(*fixture, &frame) && frame.async == async && frame.builds == 1);
        CHECK(part8_async.attempts == attempts + 1);
    }
    return true;
}

} // namespace

int main() {
    bool ok = true;
    ok &= check_client();
    ok &= check_off();
    ok &= check_always();
    ok &= check_content_type();
    ok &= check_content_subsurface();
    ok &= check_switch();
    if (ok) {
        puts("tearing mode PASS client=hint off=never always=forced video,photo=sync "
             "switch=next-frame");
    }
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
