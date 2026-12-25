#include "session_lock.hpp"

#include "desktop.hpp"
#include "scene.hpp"
#include "tty_input.hpp"
#include "wayland_listener.hpp"
#include "wlr_compat.hpp"

#include <cstdio>
#include <list>
#include <new>
#include <tuple>

extern "C" {
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_session_lock_v1.h>
}

namespace seaside {
namespace {

// How soon to draw again when a monitor has not shown a locked frame.
constexpr int retry_ms = 100;
// After this many tries, a monitor that still shows the desktop is switched off.
constexpr int tries_before_blank = 10;

struct Screen {
    SessionLockState *owner;
    wlr_session_lock_surface_v1 *role;
    Listener<Screen> map, unmap, destroy;
};

} // namespace

struct SessionLockState {
    SessionLockState(Scene &scene, TtyInput &input, Desktop &desktop, SessionLock::Hooks hooks)
        : scene(scene), input(input), desktop(desktop), hooks(std::move(hooks)) {}
    ~SessionLockState() {
        forget_holder();
        if (active) {
            scene.lock_unwatch();
        }
        if (manager) {
            wl_list_remove(&new_lock.listener.link);
            wl_list_remove(&manager_destroy.listener.link);
        }
        if (settle_idle) {
            wl_event_source_remove(settle_idle);
        }
        if (retry) {
            wl_event_source_remove(retry);
        }
    }
    SessionLockState(const SessionLockState &) = delete;
    SessionLockState &operator=(const SessionLockState &) = delete;

    void forget_screen(Screen &screen) noexcept {
        for (auto *listener : {&screen.map, &screen.unmap, &screen.destroy}) {
            wl_list_remove(&listener->listener.link);
        }
        screens.remove_if([&](const Screen &entry) { return &entry == &screen; });
    }

    void forget_holder() noexcept {
        while (!screens.empty()) {
            forget_screen(screens.front());
        }
        if (std::exchange(holder, nullptr)) {
            for (auto *listener : {&new_surface, &unlock, &holder_destroy}) {
                wl_list_remove(&listener->listener.link);
            }
        }
        told = false;
    }

    SessionLock::Status status() const noexcept {
        return {.locked = active && covered, .lock_screen = active && holder != nullptr};
    }

    void report() noexcept {
        if (const auto now = status(); now != reported) {
            reported = now;
            try {
                hooks.status_changed();
            } catch (...) {
                std::fputs("seaside: could not report the session lock\n", stderr);
            }
        }
    }

    void changed(bool locked) noexcept {
        try {
            hooks.changed(locked);
        } catch (...) {
            std::fputs("seaside: could not finish a session lock change\n", stderr);
        }
    }

    // Runs between callbacks, so a monitor that is being switched off already
    // is, and it never answers a lock screen in the middle of its own request.
    void settle_later() noexcept {
        if (active && !settle_idle) {
            settle_idle = wl_event_loop_add_idle(
                loop,
                [](void *data) {
                    auto &state = *static_cast<SessionLockState *>(data);
                    state.settle_idle = nullptr;
                    state.settle();
                },
                this);
        }
    }

    bool everything_covered() const noexcept {
        try {
            return scene.lock_covers() && hooks.others_dark();
        } catch (...) {
            return false;
        }
    }

    void try_again() noexcept {
        retry_armed = false;
        if (active && !covered && !everything_covered()) {
            if (++tries % tries_before_blank == 0) {
                scene.lock_blank(
                    [](wlr_output *output, void *data) {
                        try {
                            return static_cast<SessionLockState *>(data)->hooks.blank(output);
                        } catch (...) {
                            return false;
                        }
                    },
                    this);
            }
            scene.lock_retry();
        }
        settle();
    }

    void settle() noexcept {
        if (!active || (covered && (told || !holder))) {
            return;
        }
        // Once the desktop is gone it stays away, also from monitors that are
        // added later. They must not hold up a lock screen that takes over.
        if (!covered && !everything_covered()) {
            // Frames on other monitors get here too and must not put it off.
            if (!std::exchange(retry_armed, true)) {
                wl_event_source_timer_update(retry, retry_ms);
            }
            return;
        }
        covered = true;
        if (holder && !told) {
            told = true;
            wlr_session_lock_v1_send_locked(holder);
        }
        report();
    }

    void focus_screen() noexcept {
        double x = 0, y = 0;
        try {
            std::tie(x, y) = hooks.pointer();
        } catch (...) {
        }
        input.set_lock_focus(scene.lock_keyboard(x, y));
    }

    void accept(wlr_session_lock_v1 &lock) noexcept {
        bool available = false;
        try {
            available = !holder && hooks.available();
        } catch (...) {
        }
        if (available && !active) {
            available = scene.lock(
                [](void *data) { static_cast<SessionLockState *>(data)->settle_later(); }, this);
        }
        if (!available) {
            // The client learns that it holds no lock, and its surfaces do nothing.
            wlr_session_lock_v1_destroy(&lock);
            return;
        }
        holder = &lock;
        new_surface.connect(lock.events.new_surface, *this, [](wl_listener *listener, void *data) {
            Listener<SessionLockState>::from(listener).add_screen(
                *static_cast<wlr_session_lock_surface_v1 *>(data));
        });
        unlock.connect(lock.events.unlock, *this, [](wl_listener *listener, void *) {
            Listener<SessionLockState>::from(listener).release();
        });
        holder_destroy.connect(lock.events.destroy, *this, [](wl_listener *listener, void *) {
            Listener<SessionLockState>::from(listener).abandon();
        });
        if (std::exchange(active, true)) {
            scene.lock_abandoned(false);
        } else {
            covered = false;
            tries = 0;
            // The desktop is already gone from the scene. First stop what can
            // still act on it, then take its keyboard and pointer away.
            changed(true);
            desktop.set_locked(true);
            input.set_locked(true);
        }
        settle_later();
        report();
    }

    void add_screen(wlr_session_lock_surface_v1 &role) noexcept {
        if (!active || !scene.add_lock_surface(&role)) {
            wl_client_post_no_memory(wl_resource_get_client(role.resource));
            return;
        }
        try {
            screens.push_back({this, &role, {}, {}, {}});
        } catch (const std::bad_alloc &) {
            wl_client_post_no_memory(wl_resource_get_client(role.resource));
            return;
        }
        auto &screen = screens.back();
        screen.map.connect(role.surface->events.map, screen, [](wl_listener *listener, void *) {
            auto &owner = *Listener<Screen>::from(listener).owner;
            owner.focus_screen();
            owner.input.refresh_pointer();
        });
        screen.unmap.connect(role.surface->events.unmap, screen, [](wl_listener *listener, void *) {
            Listener<Screen>::from(listener).owner->focus_screen();
        });
        screen.destroy.connect(role.events.destroy, screen, [](wl_listener *listener, void *) {
            auto &gone = Listener<Screen>::from(listener);
            gone.owner->forget_screen(gone);
        });
    }

    // wlroots lets only the holder get here, and only after it was told that
    // the session is locked.
    void release() noexcept {
        if (!active || !told) {
            return;
        }
        forget_holder();
        input.set_lock_focus(nullptr);
        scene.unlock();
        input.set_locked(false);
        active = covered = false;
        changed(false);
        report();
        desktop.set_locked(false);
    }

    void abandon() noexcept {
        forget_holder();
        if (active) {
            input.set_lock_focus(nullptr);
            scene.lock_abandoned(true);
            std::fputs("seaside: the lock screen ended without unlocking\n", stderr);
            settle_later();
            report();
        }
    }

    Scene &scene;
    TtyInput &input;
    Desktop &desktop;
    SessionLock::Hooks hooks;
    wl_event_loop *loop = nullptr;
    wl_event_source *settle_idle = nullptr;
    wl_event_source *retry = nullptr;
    wlr_session_lock_manager_v1 *manager = nullptr;
    wlr_session_lock_v1 *holder = nullptr;
    std::list<Screen> screens;
    bool active = false;
    bool covered = false;
    bool told = false;
    bool retry_armed = false;
    int tries = 0;
    SessionLock::Status reported;
    Listener<SessionLockState> new_lock, manager_destroy, new_surface, unlock, holder_destroy;
};

std::unique_ptr<SessionLock> SessionLock::create(wl_display *display, Scene &scene, TtyInput &input,
                                                 Desktop &desktop, Hooks hooks) noexcept try {
    auto state = std::make_unique<SessionLockState>(scene, input, desktop, std::move(hooks));
    state->loop = wl_display_get_event_loop(display);
    state->retry = wl_event_loop_add_timer(
        state->loop,
        [](void *data) {
            static_cast<SessionLockState *>(data)->try_again();
            return 0;
        },
        state.get());
    state->manager = state->retry ? wlr_session_lock_manager_v1_create(display) : nullptr;
    if (!state->manager) {
        return nullptr;
    }
    state->new_lock.connect(state->manager->events.new_lock, *state,
                            [](wl_listener *listener, void *data) {
                                Listener<SessionLockState>::from(listener).accept(
                                    *static_cast<wlr_session_lock_v1 *>(data));
                            });
    state->manager_destroy.connect(state->manager->events.destroy, *state,
                                   [](wl_listener *listener, void *) {
                                       auto &gone = Listener<SessionLockState>::from(listener);
                                       wl_list_remove(&gone.new_lock.listener.link);
                                       wl_list_remove(&gone.manager_destroy.listener.link);
                                       gone.manager = nullptr;
                                   });
    return std::unique_ptr<SessionLock>(new SessionLock(std::move(state)));
} catch (...) {
    return nullptr;
}

SessionLock::SessionLock(std::unique_ptr<SessionLockState> state) noexcept
    : state_(std::move(state)) {}
SessionLock::~SessionLock() noexcept = default;

bool SessionLock::active() const noexcept {
    return state_->active;
}

SessionLock::Status SessionLock::status() const noexcept {
    return state_->status();
}

} // namespace seaside
