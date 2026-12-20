# Seaside responsiveness and latency plan

Verified against `main` at `1b03f19` (source identical to v1.4.0, `39bf29e`) and the vendored wlroots 0.20.2 with `scanout-transform.patch` applied. This replaces the unverified draft committed in `1b03f19`.

## Summary

Seaside can post higher average frame rates than Windows and still feel slower, because frame rate and input-to-photon delay are separate. The review found six causes that hold up against the code, in rough order of effect:

1. **Frames are committed just after a vblank instead of just before the next one.** Seaside commits inside wlroots' `frame` event, which fires at the start of a refresh. Under continuous damage every cursor position and client buffer waits most of a refresh before it is submitted, then a full refresh before it is shown. This costs about 0.75–0.9 of a refresh in steady state: roughly 5 ms at 144 Hz and 15 ms at 60 Hz. (Phase 2)
2. **Tearing rarely survives a game session.** One rejected async flip turns tearing off for that window, and the kernel rejects any async flip in which the cursor plane changed. Hiding the cursor on pointer lock is such a change, so tearing usually dies as gameplay starts. On Intel with any kernel, and on kernels 6.8 to 6.10 and 6.15 to 6.17.2 with any driver, it can never work through wlroots as built. Tearing also happens only when the game asks for it: `allow_tearing` permits it and cannot force it, so no setting guarantees that vsync is off. (Phase 1)
3. **Input is written to clients only after the compositor has rendered.** There is no explicit client flush anywhere in `src/`, so an input event delivered in the same loop iteration as a frame waits for that frame's build, render and commit. (Phase 1)
4. **Common situations knock a game off direct scanout and tearing.** Any screen-capture session composites every frame for as long as it exists. A focused window or pop-up over the game drops fullscreen for the whole output. Fullscreen transitions resize every tiled window and can issue a blocking output commit from an input handler. (Phases 1–3)
5. **The compositor has no scheduling priority.** Its single thread competes with game threads at normal priority, and its GPU context runs at the same priority as the game's. (Phases 1 and 3)
6. **`wp_fifo_v1` is missing.** SDL3 routes games to Xwayland on any compositor without it, and Mesa raises the Vulkan swapchain minimum image count. (Phase 3)

About a third of the draft did not survive. One proposed fix would have broken mouse input in Proton games, several "critical" items cost microseconds, and two fixes would have done nothing. The full list is under [Removed from the draft](#removed-from-the-draft).

Nothing here has been measured. Every figure is frame arithmetic or an estimate from reading the code, and Seaside has not yet been qualified on physical hardware (`Specification/PUBLIC_DOCUMENTATION.md:3-16`). Phase 0 exists so that each later item is accepted or rejected on numbers.

## How this was verified

Twenty-one subagent reviews (Claude Opus 5.5, medium effort) were run in five rounds, and decisive citations were spot-checked by hand after each:

1. Eleven each read one area of the code and the vendored wlroots: the draft's sections, plus the render path and the event loop, which the draft had not read.
2. Two checked the feasibility of designs that came out of the first round (items 2.1 and 2.3).
3. Three reviewed this document: two checked every citation and code claim against the source, and one reviewed the design for defects and interactions between items. Their corrections are applied.
4. Three researched open questions from upstream source and vendor documentation: how Hyprland and Windows treat a fullscreen game when something else takes focus (item 2.5), and what the kernel drivers and other compositors do near vblank (item 2.2).
5. Two covered the 360 Hz target: a sweep of `src/` and the unmerged branches for anything that assumes a slower display, and a reading of amdgpu and four compositors for how tearing and VRR combine (items 1.10 and 1.11).

Limits of the review:

- No builds and no measurements were run.
- Kernel, driver, Mesa, SDL, Xwayland and Wine facts come from upstream sources fetched during the review, and are marked *(upstream)*.
- Statements about other compositors are marked *(web)* and were not checked beyond the cited source.
- Windows behaviour was checked only for the fullscreen policy in item 2.5, against Microsoft's documentation. Its latency was not checked.

## Latency model

`P` is the refresh period. `m` is how long before scanout starts the frame must be committed: the display's vertical blanking time, a few tenths of a millisecond on common modes, plus a safety margin of about 1–2 ms. "Today" is read from the code; "after" assumes Phases 1 and 2.

| Scenario | Today | After | Items |
|---|---|---|---|
| Cursor, continuous motion | Motion waits 1–2 `P` before scanout starts (average 1.5 `P`) | Average 0.5 `P` + `m` | 2.2, 2.3 |
| Cursor or client, first event on an idle output | Committed at once, shown at the next vblank | Unchanged; already near-optimal | — |
| Client paced by frame callbacks (vsynced games, most apps) | About 2 `P` from callback to scanout | `P` + `m` | 2.2 |
| Uncapped game with vsync, composed or scanned out | Frame shown is `P` older than it need be | Older by `m` only | 2.1, 2.2 |
| Game with vsync off | Tearing usually off, so as the row above | Flip on arrival, except on frames where a visible cursor changed | 1.2, 1.3 |
| VRR below the maximum refresh rate | Flip on arrival | Unchanged | — |
| VRR at or above the maximum refresh rate | As fixed refresh | Saves `P_min` − `m` | 2.2 |
| Any input event that shares a loop iteration with a frame | Delivered after render and commit | Delivered before | 1.1 |

With `m` at 2 ms, `P` − `m` is about 4.9 ms at 144 Hz, where `P` is 6.94 ms, and about 14.7 ms at 60 Hz.

The game rows assume no capture session on that output. Until item 3.1 lands, any capture composites every frame and disables tearing.

## Reference target: AMD at 360 Hz

The plan is tuned for an AMD GPU driving a 360 Hz display, where the refresh period is 2.78 ms. Other hardware is covered, but where a choice has to favour one case it favours this one.

**What the refresh rate changes.** Arithmetic, with the scheduler from item 2.2 at its 1.0 ms floor and 0.3 ms of blanking:

| | 60 Hz | 144 Hz | 360 Hz |
|---|---|---|---|
| Refresh period `P` | 16.7 ms | 6.9 ms | 2.8 ms |
| Cursor in continuous motion today, 1.5 `P` | 25.0 ms | 10.4 ms | 4.2 ms |
| After item 2.2, 0.5 `P` + 1.3 ms | 9.6 ms | 4.8 ms | 2.7 ms |
| Saved, at best | 15.4 ms | 5.6 ms | 1.5 ms |
| Cost of one missed deadline | 16.7 ms | 6.9 ms | 2.8 ms |

Three things follow.

1. **The scheduler is worth least here and risks most.** It saves about 1.5 ms at best, and a miss costs 2.8 ms and uneven pacing. On amdgpu the flip is programmed by a normal-priority kernel worker, which a saturated CPU can delay by about a whole refresh at this rate (item 2.2). So at 360 Hz the scheduler runs at its floor margin, caps at `P / 2` and falls back to immediate commits quickly. It stays in the plan because it is worth 5–15 ms on slower displays.
2. **The paths with no deadline are worth most.** A tearing flip, and a VRR flip below the maximum rate, are both shown when they arrive. amdgpu does not throttle tearing flips, and under VRR it accepts a flip anywhere in the stretched blanking interval *(upstream: `amdgpu_dm.c:9838-9861`, `:10781-10782`, kernel 6.18)*. Both need the game on direct scanout. The order of value for this target is therefore:
   1. Tearing that stays on and does not depend on the game asking: items 1.2, 1.3 and 1.10.
   2. VRR that can be switched without stalling the loop: items 1.7 and 1.11.
   3. Staying on direct scanout: items 2.5, 3.1 and 3.2.
   4. Input delivery, priority and input-path CPU: items 1.1, 1.4 and 1.5.
   5. No GPU work for cursor-only frames: items 2.3 and 2.4.
   6. The scheduler and its gate: items 2.1 and 2.2.
3. **Every per-frame cost is a larger share of the frame.** 100 µs is 0.6% of a 60 Hz frame and 3.6% of a 360 Hz one. A sweep of `src/` and the three unmerged branches for anything that assumes a slower display found these, each now in the item named:

   | Finding | Where | Item |
   |---|---|---|
   | A window move runs a full projection and publish on every motion event; only resize is paced to frames | `src/desktop.cpp:1194-1209` | 1.5 |
   | `CursorPacing` engages below half the refresh rate, which at 360 Hz is any game under 180 FPS, and waits on a millisecond timer padded by 1 ms and capped "for 60 Hz" | `origin/perf/10-pointer-work:src/cursor_pacing.cpp:14`, `:86`, `:110-111` | 1.8 |
   | The fifo branch releases a waiting commit from an idle callback that runs after the frame handler, so a vsynced game can drop to half rate while a visible cursor moves | `origin/perf/06-vulkan-fifo:src/surface_fifo.cpp:41-48`, `:374-382` | 3.3 |
   | Window capture is paced by a fixed 16 ms timer | `src/window_capture.cpp:104-108` | 3.9 |
   | One IPC peer may hold the loop for 1 ms a turn, 36% of a frame | `src/ipc.cpp:31-32`, `:436` | 3.9 |
   | The scanout-format feedback debounce counts 30 frames, which is 83 ms at 360 Hz against 500 ms at 60 Hz | `src/scene_bridge.cpp:770` | 3.9 |
   | Tests and fixtures hard-code 60 Hz, and the headless backend cannot run at 360 Hz | see item 0.2 | 0.2 |

   Checked and fine at 360 Hz: mode selection picks the highest refresh rate at the preferred resolution and matches a requested rate within 0.5 Hz (`src/tty_drm.cpp:1284-1298`); the per-present checks are constant-time (`src/tty_drm.cpp:546-620`); pointer motion makes no allocation, IPC call or extra system call per event; and the frame counters are 64-bit.

**Settings for this target once Phase 1 lands.**

- `tearing = "always"` (item 1.10), so presentation never waits for vblank whatever the game's own vsync setting.
- Adaptive sync on or off to taste, switchable from a key (item 1.11). With it on, frames below 360 FPS start a new refresh as they arrive and do not tear; above 360 FPS they tear. With it off, every frame tears.
- Kernel 6.11 or later.

## Phase 0 — Measure first

### 0.1 Add the trace points and counters the plan needs

`seasidectl trace` records two events per frame, `commit` and `present`, with `commit_seq`, `presentation_mode`, `tearing`, `presentation_ns` and `observed_ns` (`src/session_entry.cpp:556-587`). It has no input events, no frame start, no render duration and no vblank sequence, so it cannot yet show the effect of any Phase 1 or 2 item. The specification requires tracing to stay opt-in; plain counters may be always on.

Add these trace events:

| Event | Where | Fields | Gates |
|---|---|---|---|
| `frame_start` | top of `output_frame`, `src/scene_bridge.cpp:2566` | `output_id`, time | 2.2 |
| `commit` (extend) | `src/scene_bridge.cpp:2499-2508` | `start_ns`, `render_cpu_ns`, `commit_ioctl_ns`, `damage_empty`, `reused`, `latched_client_commit_ns` | 2.1–2.3 |
| `present` (extend) | `output_present`, `src/scene_bridge.cpp:2090` | `vblank_seq`, `refresh_ns`, `flags` | 2.2 |
| `client_commit` | `view_commit`, `src/scene_bridge.cpp:1593`, for the fullscreen or tearing candidate only | surface commit time | 2.1, 2.2 |
| `input` | pointer motion, relative motion, button and key handlers in `src/tty_input.cpp` | `kind`, device time, receive time, loop iteration | 1.1 |
| `loop.iter` | replace `wl_display_run` (`src/server.cpp:166`) with an explicit poll, dispatch, flush loop | wake, done and flush times; emitted when busy time exceeds 1 ms | 1.1, 1.4 |
| `span` | around `sync_fullscreen`, `Session::publish`, `TtyDrm::set_cursor_surface`, `prepare_blur`, IPC `Peer::request` | name, duration | 1.7, 2.4, 3.8 |

Add these always-on counters to `seasidectl debug render`, per output:

- `scanout_frames`, `composed_frames`, `reused_frames`, `missed_vblanks`
- `tearing`: `attempts`, `async_ok`, `rejected`, `sync_fallback`, `skipped_cursor`, `skipped_backoff`, `backoff_ms`, `last_reject`
- `cpu_policy`, `cpu_priority`, `cpu_source`, `rt_revoked`, `gpu_priority`
- `max_loop_stall_us` and a loop busy-time histogram
- A specific fallback reason in place of the generic "scene or buffer not eligible for scanout" (`src/scene_bridge.cpp:2524-2530`): the lock source (capture, blur, config), the render-list length and the kind of the top node

Raise the trace entry limit or make it configurable. On one 360 Hz output the 20,000-entry cap (`src/trace.hpp:20`) stops a trace after about 28 seconds with today's two events a frame. The new `input` event would fill it in under 2.5 seconds at 8 kHz polling, so record input as one aggregate per loop iteration (count, first and last device time), not one entry per event.

### 0.2 Extend the frame-pacing benchmark

`tests/integration/frame_pacing_client.cpp` is a fixed 60 Hz SHM client driven by a timer and gated on frame callbacks, and `tests/session/part12_frame_pacing.py` reports only present-interval percentiles and missed refreshes. `tools/record-baseline` records build inputs and is not a performance benchmark.

1. Report callback-to-present and commit-to-present p50, p95 and p99 from the data the client already logs.
2. Make the period configurable and add two client modes: render immediately on `frame_done`, and uncapped.
3. Add a uinput motion injector and report motion to cursor-present latency from the new `input`, `commit` and `present` events.

4. Fix the benchmark's miss count. It compares a fixed 60 Hz client against the output's real period (`tests/session/part12_frame_pacing.py:65`, `:141`), so on a 360 Hz output it reports about five misses a frame.
5. Add a 360 Hz case to the mode-selection unit test (`tests/unit/part8_drm_modes.cpp:81`), which stops at 180 Hz.

The headless backend cannot stand in for 360 Hz. Its frame timer is `1000000 / refresh` in whole milliseconds (`backend/headless/output.c:31`, `:76`), so a 360 Hz mode runs at about 500 Hz and its presents carry no hardware clock. Headless tests of high-rate logic should use 500 Hz, whose period is exactly 2 ms and is harder than the target. Everything about real 360 Hz timing needs the reference machine.

Loop stalls, flush timing and functional counters can be measured headless or in the VM. Commit-to-present time, vblank misses, tearing, scanout, the cursor plane, VRR and GPU priority need physical hardware.

### 0.3 Hardware baseline

Run this on the real machine before changing anything, and again after each phase.

```sh
# Scanout or composed, renderer, frame counters
seasidectl debug render

# Tearing state, adaptive sync and mode, per output
seasidectl outputs

# Capture a trace. Stop before exporting; export takes no path and prints one.
seasidectl trace start; sleep 5; seasidectl trace stop
seasidectl trace export
```

What to look for:

- **Scanout.** `presentation_mode` should be `scanout` while a fullscreen game runs. If it is `composed`, the table under item 3.1 lists the possible reasons.
- **Tearing.** In `seasidectl outputs`, a `tearing` reason of `backend rejected asynchronous presentation` means either that the latch in item 1.2 has tripped or that the backend lacks the async-flip capability; today the two are reported the same way.
- **Latch phase.** The trace is JSONL under `~/.local/state/seaside/traces/` and stops itself after 60 s. Join `commit` and `present` on `(output_id, commit_seq)`. A commit whose `observed_ns` is a few hundred microseconds after the previous `present` shows the early latch.
- **Cursor frames.** With the desktop static and only the mouse moving, every commit with a non-null `presentation_mode` is a full buffer commit.
- **GPU priority.** Start with `seaside 2>~/seaside.log` and look for `Failed to obtain a high priority context`. Absence proves nothing: the success message is logged at debug level, and nothing is logged on the Vulkan renderer or when the driver lacks the extension. Item 1.4 adds an explicit field.
- **Native versus X11.** Per game, compare the default with `SDL_VIDEO_DRIVER=wayland` (SDL3), `SDL_VIDEODRIVER=wayland` (SDL2) or `PROTON_ENABLE_WAYLAND=1` (GE-Proton only).

## Phase 1 — Small, low-risk changes

### 1.1 Deliver input before frame work

**Problem.** `Server::run` calls `wl_display_run` (`src/server.cpp:166`), which writes queued events to client sockets only at the top of the next loop iteration *(upstream: libwayland)*. Within one iteration libwayland runs timers, then fd sources in epoll order, then idle callbacks. wlroots schedules an idle output's frame as an idle callback (`types/output/output.c:848-862`), and a page flip runs the frame handler directly from the DRM fd (`backend/drm/drm.c:2082-2086`). Two things follow:

- `commit_frame` can run between an input event being queued for a client and that event being written.
- When epoll reports the DRM fd before the libinput fd, the frame is built before the waiting input has even been read, so it uses a stale cursor position.

**Fix.**

1. Make the `frame` handler schedule the repaint as an idle callback and return, or return at once if one is already scheduled. Fd sources that became ready in the same epoll batch, libinput included, are then dispatched before the repaint in whichever order epoll reports them. The whole of today's `output_frame` body moves into the callback unchanged. Retry paths keep working, because they go through `wlr_output_schedule_frame` and the same handler. Remove the idle source on output destroy, and skip the repaint if the output has been disabled.
2. At the start of that callback, call `wl_client_flush()` on the seat's pointer-focused and keyboard-focused clients.
3. On the first input event of a dispatch, add a one-shot idle source that flushes the same clients. This covers iterations with no frame, and it coalesces a batch of high-rate mouse events into one write.

Use `wl_client_flush`, not `wl_display_flush_clients`. The latter destroys a client on a write error *(upstream)*, and a client destroyed in the middle of frame handling can unmap a fullscreen view and reach the blocking commit described in item 1.7.

Item 2.2 later puts its timer in front of the same callback.

**Proof.** With the `input` and `loop.iter` events, input-to-flush time falls from one frame's CPU time to tens of microseconds, in both fd orderings.

**Gain.** The compositor's build, render and commit time per affected event: about 0.2–2 ms, and more whenever a stall occurs inside the frame. Cost is microseconds.

### 1.2 Replace the tearing latch with a same-frame fallback and back-off

**Problem.** `commit_frame` sets `state.tearing_page_flip` without testing (`src/scene_bridge.cpp:2492-2498`). On failure it sets `*tearing_rejected` and schedules another frame (`:2537-2542`). The frame is not lost, but it is rendered again and its `frame_done` is late. The latch clears only when the tearing candidate changes (`:2488-2491`). Certain output commits (`:2073-2077`) and policy changes reset the candidate, which clears it on the next frame. During an uninterrupted game it is effectively permanent. There are two latches, one each for the scanout and composed paths.

Rejections are routine, not exceptional:

- wlroots adds the cursor plane's properties to every atomic commit, tearing or not (`backend/drm/atomic.c:538-561`).
- The kernel rejects an async flip when a non-primary plane's properties changed *(upstream)*. A cursor move, a cursor image change and the cursor hide on pointer lock (`src/session_entry.cpp:649-651`, `src/tty_drm.cpp:1081`) all count.
- amdgpu also rejects async flips across a change of buffer attributes such as pitch or modifier *(upstream)*, which happens on the first frame after a switch between scanout and composition.
- Seaside marks cursor-only frames async whenever a tearing candidate exists, so moving the mouse in a game menu is enough.

**Fix.** In `commit_frame`:

```
cursor_dirty = cursor moved, re-imaged or changed visibility since the last successful commit
async = candidate && now >= async_backoff_until && !cursor_dirty && frame has real damage
        && the state carries no adaptive-sync, gamma or mode change
state.tearing_page_flip = async
committed = built && wlr_output_commit_state(output, &state)
if (!committed && async) {
    transient = first attempt for this candidate, or the path or buffer attributes
                changed since the last successful async flip
    state.tearing_page_flip = false
    committed = wlr_output_commit_state(output, &state)     // same buffer, same frame
    if (!transient && ++fail_streak >= 3) {
        backoff = clamp(backoff * 2, 250 ms, 8 s)
        async_backoff_until = now + backoff
    }
    async = false
} else if (committed && async) {
    fail_streak = 0; backoff = 0; remember path and buffer attributes
}
```

- Remove both boolean latches. Move the `unsubmitted_scanout` handling (`:2510-2514`) and `pending_tearing` after the final attempt.
- Never mark a frame async when the cursor changed. Do not defer cursor updates instead: while tearing there are no vsynced frames for a deferred update to land on.
- Never mark a frame async when it also carries an adaptive-sync, gamma or mode change. The kernel rejects those, and after item 1.7 an adaptive-sync change rides on a buffer commit. `tearing_candidate` already excludes a pending night-light table (`:2144`).
- Do not call `wlr_output_test_state` first. A rejected async commit fails in atomic check with no side effects, so a test only adds an ioctl to every successful frame.
- Look for the async hint across the fullscreen view's whole surface tree, not just the root surface (`:2160-2163`). Wine's Wayland driver presents Vulkan on a subsurface *(upstream)*, so its hint is never seen today.
- Make `tearing_support()` (`:2128-2140`) check the same capability wlroots uses (`backend/drm/drm.c:121-125`: the atomic async cap on the atomic interface, the legacy cap otherwise). Today a mismatch is misreported as a backend rejection.
- Stop a drag icon on one output from disabling tearing on every output (`:2146`).

**Proof.** Extend `tests/integration/part8_frame_fault.cpp` to reject the first N async commits and assert: no failed frames, `frame_done` sent in the same dispatch, async resumes after a transient failure, and back-off after three clean failures. On hardware, the trace should show `tearing: true` presents continuing across pointer lock and menu use.

**Gain.** For a game with vsync off on amdgpu or NVIDIA with kernel 6.11–6.14 or 6.17.3 and later, tearing stays on, which saves roughly half to one refresh plus queueing. This is the largest in-game item for vsync-off play. Frames on which a visible cursor changed are still vsynced, so a game played with a visible, moving cursor gains less.

### 1.3 wlroots patch: leave an unchanged cursor plane out of tearing commits

**Problem.** Item 1.2 is not enough on some kernels and drivers *(upstream)*:

| Kernel or driver | Rule for a non-primary plane in an async flip | Result with wlroots 0.20.2 |
|---|---|---|
| 6.8–6.10 | Any `FB_ID` on a non-primary plane is rejected, changed or not. On the primary plane only `FB_ID` may change, so a new in-fence or damage clip is rejected too | Never tears |
| 6.11–6.14 | Passes if every property is unchanged | Tears while the cursor is untouched |
| 6.15–6.17.2 | Any non-primary plane in the request is rejected unless the driver's async check accepts it. amdgpu accepts overlay planes only, and NVIDIA has no check | Never tears |
| 6.17.3 and 6.18 onward | Unchanged values pass again | Tears while the cursor is untouched |
| i915 and xe, any kernel | Any plane in the state that cannot flip async is rejected | Never tears |

**Fix.** Add a patch of about 30 lines beside `scanout-transform.patch`. Record the last committed cursor state in `drm_atomic_connector_apply_commit`: visibility, framebuffer, position and hotspot. In `atomic_connector_add`, when `tearing_page_flip` is set, skip the cursor-plane block only if all four are unchanged. Otherwise keep the block and let item 1.2 fall back. Comparing visibility matters: a cursor that is disabled or leaves the output (`backend/drm/drm.c:1145-1146`, `:1229-1234`) has no pending framebuffer, and skipping that commit would leave the old cursor on screen.

**Proof.** On Intel hardware, `drm.debug=0x10` no longer logs "does not support async flips", and the trace shows async presents.

**Gain.** Tearing becomes possible at all on Intel and on kernels 6.15–6.17.2. Kernels 6.8–6.10 stay unsupported, because wlroots also sends an in-fence and damage clips on the primary plane (`backend/drm/atomic.c:358-372`); the minimum kernel for tearing is 6.11. On Intel it also depends on the buffer: i915 flips some modifiers async only on newer display hardware *(upstream)*. Report the reject reason in the tearing counters.

### 1.4 Real-time CPU scheduling through rtkit

**Problem.** There are no scheduling calls anywhere in `src/`. The loop thread reads libinput, moves the cursor, delivers input and commits frames at `SCHED_OTHER`, so under CPU saturation it waits its turn behind game and shader-compiler threads.

**Fix.** In `run_session`, after `TtyDrm::create` (`src/session_entry.cpp:1629`) and once the first output is configured, so that renderer start-up and shader compilation do not count against the real-time CPU limit:

1. `setrlimit(RLIMIT_RTTIME, {150 ms, 200 ms})` and install a `sigaction(SIGXCPU)` handler, so a bug cannot hang the machine. The signal is sent to the process, not to a thread, so the handler must demote the loop thread by its stored thread id, whichever thread runs it, and set a flag.
2. `sched_setscheduler(0, SCHED_RR | SCHED_RESET_ON_FORK, {1})`. This succeeds when `RLIMIT_RTPRIO` allows it.
3. On `EPERM`, call rtkit's `MakeThreadRealtime(gettid(), 1)` on the system bus with a one-second timeout. All three packages already depend on rtkit (`packaging/PKGBUILD:13`, `packaging/fedora/seaside.spec:16`, `packaging/ubuntu/build-package:59`).
4. If both fail, continue at normal priority. No step may abort startup.

`SCHED_RESET_ON_FORK` keeps every thread and child created afterwards at `SCHED_OTHER`, and threads that already exist are unaffected, so the work queue, driver threads and all launched programs need no handling. Priority 1 stays below PipeWire. Do not give the Xwayland bridge or Xwayland real-time priority: Xwayland runs work on behalf of arbitrary X clients.

Report `cpu_policy`, `cpu_priority`, `cpu_source` and `rt_revoked` in `seasidectl debug render`, and log one line at startup. Query the GPU context priority with `eglQueryContext` through `wlr_gles2_renderer_get_egl` and report it as `gpu_priority`.

**Proof.** `ps -L -o tid,cls,rtprio,comm` shows the loop thread as `RR` and driver threads as `TS`. Under a `stress-ng` CPU load, the `loop.iter` histogram's tail and `max_loop_stall_us` fall.

**Gain.** The loop thread's wake-up delay under CPU saturation falls from roughly 1–3 ms to tens of microseconds. There is no gain when cores are idle, which includes most GPU-bound play. The GL driver's threads, the Xwayland bridge and Xwayland stay at normal priority, and so does the kernel's commit worker on amdgpu (item 2.2 has the per-driver table), so the end-to-end gain is smaller than that figure. On NVIDIA the commit runs in the loop thread and is covered. GPU priority is item 3.4.

### 1.5 Input-path CPU

All of this saves CPU, not latency: a hit-test costs about 0.1–2 µs, and the locked-pointer path already does none.

Hit-tests and `wl_pointer.frame` events per event today:

| Case | Hit-tests | Frames |
|---|---|---|
| Unlocked motion, no constraint object anywhere | 1 | 1 |
| Unlocked motion, a constraint object exists | 2 | 1 |
| Confined motion | 4 | 1 |
| Locked motion | 0 | 1 (required; it closes the relative-motion group) |
| Fullscreen commit, surface owns a constraint | 4 | 2, both empty |
| Fullscreen commit, no constraint on the surface | 1 or 2 | 1, empty |

**Fix.**

1. In `refresh_pointer_focus` (`src/tty_input.cpp:876-881`), send `wl_pointer.frame` only when the focused surface is unchanged and the fixed-point position changed. Enter and leave already send their own frame. This removes every per-commit empty frame.
2. Cherry-pick `3e4b6b0` and then `c3ab042` from `origin/perf/10-pointer-work`, which reuse the hover result and skip the constraint commit hook when the desktop refresh already ran for that commit. `3e4b6b0` conflicts at `src/desktop.cpp:739-742`, where main renamed `project()` and `fitting_.contains()`. One test hunk in `c3ab042` depends on `fde902b` from item 1.8, so pick it after that commit or drop the hunk. Extend the reuse to the unlocked case so a live constraint object costs one hit-test, not two.
3. Return the post-clamp hit from `confine_delta` and pass it to `update_pointer_target`, taking confined motion from four hit-tests to two.
4. Cherry-pick `68cb807` and then `dff8bf5` (idle fast path); both apply cleanly. Hygiene only.
5. Pace window moves to frames, as resizes already are (`src/desktop.cpp:1194-1206`). Today every motion event during a move calls `apply_drag_motion` (`:1209`), which runs a projection and a publish. Store the latest point and apply it in `before_frame`.

Leave `handle_pointer_frame` (`src/tty_input.cpp:1246`) alone; see the first row of [Removed from the draft](#removed-from-the-draft).

**Proof.** In `tests/unit/tty_input_test.cpp`: two commits of a fullscreen surface under a stationary pointer produce no `wl_pointer.frame`; a projection change produces motion then frame; hit-test counts match the targets above.

**Gain.** At 8 kHz confined, about 0.2–3% of a core. At 360 FPS, up to 720 fewer messages a second relayed through the bridge and Xwayland. A window move at 8 kHz stops costing a projection per event.

### 1.6 Honour the cursor position hint on unlock

**Problem.** wlroots stores `zwp_locked_pointer_v1.set_cursor_position_hint`, and nothing in `src/` reads it (`leave_constraint`, `src/tty_input.cpp:156-171`). Xwayland emulates `XWarpPointer` with a locked pointer plus this hint *(upstream)*, and SDL3's warp fallback does the same, so the cursor jumps when a game unlocks.

**Fix.** In `leave_constraint` and `handle_constraint_destroy`, read `constraint->current.cursor_hint` before sending `deactivated`, because a one-shot constraint is destroyed synchronously. Map surface coordinates to layout coordinates and place the pointer there.

**Proof.** A unit test on the locked-pointer hint, and an X11 game that warps with a hidden cursor keeps its position after unlock.

### 1.7 Take the VRR toggle off the projection path

**Problem.** With `adaptive_sync = "fullscreen"`, `OutputConfig::sync_fullscreen` (`src/output_config.cpp:410-440`) commits the adaptive-sync change on its own. A commit with no buffer is a blocking KMS commit in wlroots 0.20.2 (`backend/drm/drm.c:955-956`), which holds the main loop for one to two refresh periods. It is called from `publish()` (`src/session_entry.cpp:1075-1077`), which every projection runs, and `has_fullscreen` follows local focus (`src/window_manager.cpp:906-907`). So it fires on fullscreen enter and leave, on workspace switches, and whenever focus moves to another window over the game, from inside an input handler.

**Fix.** Record a pending adaptive-sync request on the scene output and apply it in `commit_frame` beside `prepare_night_light`, using `wlr_output_state_set_adaptive_sync_enabled` on the next buffer commit so the commit stays non-blocking. Force a frame the way `lut_request` does. On failure, retry once on a composed frame, then fall back to the standalone commit. Debounce focus flaps by about 500 ms.

**Proof.** The `sync_fullscreen` span is microseconds, and a counter added in `configure_output` (`src/tty_drm.cpp:1310-1337`) records no standalone commit during fullscreen transitions. The frame trace cannot show this, because that commit path is not traced.

**Gain.** Removes a 7–33 ms main-loop stall on each transition. Only affects users who enable adaptive sync.

### 1.8 Rebase the cursor commits from `perf/10-pointer-work`

`git merge-tree` shows `src/tty_drm.cpp`, `src/tty_input.cpp` and `src/session_entry.cpp` merging cleanly; the conflicts are in `meson.build`, `src/desktop.cpp` and one test fixture.

- **`fde902b`** reuses converted cursor pixels on metadata-only commits. Today every cursor surface commit and every `set_cursor` request (`src/tty_input.cpp:545-552`, `:576`) calls `wlr_texture_read_pixels`, and wlroots calls `glFinish()` first (`render/gles2/texture.c:205`).
- **`d35eb07` and `45bf113`** wait for an unsignalled acquire point. Today the default arrow is shown and stays until the client commits again (`src/tty_drm.cpp:216-217`). Change the branch so the previous image is kept while waiting.
- **`72e9ff3` (`CursorPacing`)** holds the physical cursor move on a fullscreen VRR output while the game's frame interval is at least two refresh periods, so mouse movement stops driving the display to its maximum rate. It is still needed after Phase 2, because the scheduler does not delay an idle VRR output. It trades up to 18 ms of cursor latency for stable frame times, as Hyprland's `cursor:no_break_fs_vrr` does *(web)*. Three things to fix when rebasing:
  - It depends on its frame listener being registered before the scene's.
  - Its threshold is in refresh periods (`cursor_pacing.cpp:86`). At 360 Hz that engages it for any game under 180 FPS. Use an absolute frame time.
  - It waits on a millisecond timer, rounded up and padded by 1 ms, with an 18 ms cap chosen for 60 Hz (`:14`, `:110-111`). At 360 Hz the padding alone is 36% of a refresh. Use a `timerfd`.

Item 2.4 removes the readback altogether; this step removes most of its cost first.

### 1.9 One-line protocol additions

- Create `wp_single_pixel_buffer_manager_v1`. It is listed in the isolated-workspace allow-list (`src/output_capture.cpp:612`) and never created.
- Raise `wp_cursor_shape_manager_v1` to version 2 and `xdg_wm_base` to version 7.
- Create `wp_alpha_modifier_v1`.
- Create `wp_content_type_manager_v1`. Item 1.10 uses it to leave video and photo surfaces vsynced.
- Add `wp_linux_drm_syncobj_manager_v1` and `wp_tearing_control_manager_v1` to the same allow-list. Low value: that list only applies to `seasidectl launch --workspace` clients, and games do not run that way.

**Proof.** A registry test asserts that every name in `ordinary_app_globals` is advertised.

### 1.10 A tearing mode that does not wait to be asked

**Problem.** `[render] allow_tearing` cannot guarantee that vsync is off. It only permits tearing: `tearing_candidate` makes the top fullscreen view a candidate only when its root surface carries the async presentation hint (`src/scene_bridge.cpp:2163-2168`), and the config example says "client-requested" (`Specification/SEASIDE_CONFIG_EXAMPLE.toml:122-124`). Which games send the hint *(upstream: Xwayland 26.1, Mesa 26.3)*:

| Game | In-game vsync off | Hint sent |
|---|---|---|
| Vulkan through Xwayland (native, DXVK, VKD3D), immediate mode | Yes | Yes, from Xwayland 23.2 |
| Vulkan through Xwayland, mailbox mode | Yes | No |
| OpenGL through Xwayland | Yes | No. Mesa sends the plain async option, never the tearing one |
| Native Wayland Vulkan, immediate mode | Yes | Yes |
| Any game with its own vsync on | No | No |

**Fix.** Replace the boolean with `[render] tearing = "off" | "client" | "always"`, default `"client"`. Keep reading `allow_tearing`, mapping `true` to `"client"` and `false` to `"off"`.

In `"always"`, `tearing_candidate` returns the top fullscreen view without consulting the hint. The rest of the test is unchanged, so tearing still needs a fullscreen window and nothing above it.

- **Exclusion.** Leave a surface vsynced when its content type is video or photo (`wlr_surface_get_content_type_v1`, with the manager created in item 1.9). Players such as mpv set it; browsers generally do not, so fullscreen browser video tears unless adaptive sync is on. Hyprland, KWin and Sway force tearing through per-window rules and exclude nothing *(upstream)*; Seaside has no window rules, so the content type and the run-time toggle in item 1.11 are the escape hatches.
- **Frame pacing.** A client paced by frame callbacks runs uncapped in this mode. The callback follows each commit and a tearing flip completes almost at once, so the game's own vsync setting stops limiting it. That is the intent, and it is what the other three compositors do *(upstream, inferred from their source)*. A user who wants a limit sets one in the game.
- **Reporting.** `seasidectl outputs` shows whether tearing is on because the client asked or because it was forced.

**With adaptive sync.** Seaside already sends tearing flips while adaptive sync is on; nothing in the tearing path checks it, and wlroots re-sends the unchanged `VRR_ENABLED` value on every commit. On amdgpu *(upstream, kernels 6.8 and 6.18; the hardware behaviour is inferred from the driver's code, not from register documentation)*:

- **Below the maximum rate,** a tearing flip arrives while the display is holding its blanking interval open. It ends the interval and starts a new refresh with the new frame, so nothing tears.
- **Above the maximum rate,** it lands during scanout and tears. Latency stays at its lowest and the refresh rate stays at 360 Hz.
- **Below the display's minimum rate,** the driver repeats frames at a fixed length, and a tearing flip can land mid-scanout and tear.
- **Switching adaptive sync** cannot ride a tearing flip. The kernel rejects a changed `VRR_ENABLED` in one, which is why item 1.2 keeps those frames synchronous.

KWin has a combined mode for exactly this; Hyprland and Sway treat the two settings as independent, as Seaside does; gamescope uses synchronous flips whenever VRR is active *(upstream)*.

**Proof.** A headless test: with `tearing = "always"`, a fullscreen client that never sets the hint gets `tearing: true` presents, and a surface with content type video does not. On the reference machine, with adaptive sync on, a game capped at 300 FPS shows no tear line and one capped at 500 FPS does; the trace shows `tearing: true` in both.

**Gain.** Every fullscreen game is shown on arrival, including OpenGL and mailbox-mode games that cannot ask for it. On this target it is the item that makes "vsync off" a property of the compositor.

### 1.11 Switch adaptive sync at run time

**Problem.** `[render] adaptive_sync` takes `"off"`, `"fullscreen"` or `"always"` (`src/config.cpp:700-704`), and an edit to the config file applies live. That is the only way to change it:

- The runtime settings interface has six settings and none under `[render]` (`src/config_edit.hpp:10-17`).
- `seasidectl` has no command for it, and there is no keybinding action.
- A live change goes through the whole output apply path (`src/session_entry.cpp:878-881`), which tests and commits the output on its own. That is the blocking commit item 1.7 removes for fullscreen transitions.

**Fix.** Follow the night-light pattern (`src/seasidectl.cpp:199-206`, `src/bindings.cpp:219-228`):

1. Add `render.adaptive_sync` to `Setting`, accepting `off`, `fullscreen`, `always` and `toggle`. `toggle` switches between `off` and the last value that was not `off`, or `fullscreen` if there was none.
2. Add `seasidectl adaptive-sync off|fullscreen|always|toggle|status`.
3. Add a keybinding action `adaptive_sync` with the same arguments.
4. When `render.adaptive_sync` is the only field that changed, skip `outputs_.apply` and hand the request to item 1.7's path, so the change rides the next buffer commit and never blocks the loop.

Do the same for the tearing mode from item 1.10, so both can be bound to keys.

**Proof.** A headless test toggles the setting during continuous frames and asserts no standalone commit, using the counter from item 1.7, and that `seasidectl outputs` reports the new state within one frame.

**Depends on** item 1.7.

## Phase 2 — Frame scheduling

Build these in order. Items 2.1 and 2.2 must ship together for games: late latching without ready-buffer gating makes missed flips more likely, not less. Items 1.1 and 1.7 are prerequisites: 2.2 builds on the deferred repaint from 1.1, and 2.1 applies client commits inside the repaint, where a commit that unmaps a fullscreen view would otherwise reach the blocking adaptive-sync commit that 1.7 removes.

### 2.1 Hold client commits until their buffer has finished rendering

**Problem.** wlroots holds an explicit-sync commit only until its acquire point exists (`types/wlr_linux_drm_syncobj_v1.c:236-238`, `DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE`), not until it is signalled. Implicit-sync dmabuf commits are not held at all. When the compositor samples or scans out such a buffer, the wait moves into the GPU pass or into KMS as an in-fence, so an unfinished client frame makes the flip miss its vblank and occupies the output's only page-flip slot meanwhile, which also blocks the cursor. A late latch picks the newest commit, which for a GPU-bound game is the one least likely to be finished.

**Design.** No wlroots patch is needed. `prepare_cpu_upload` in `src/wlroots_bridge.cpp:183-214` already does this for explicit-sync SHM buffers, with a waiter at `flags = 0`, `wlr_surface_lock_pending` and `wlr_surface_unlock_cached`. Generalise it:

1. Add one `client_commit` listener to the existing per-surface addon, after the one registered at `src/wlroots_bridge.cpp:314`. Act only on commits that attach a buffer. Skip when the buffer is the surface's current buffer or belongs to an already cached state, which avoids a client deadlocking on its own pending release.
2. **Explicit sync:** probe the acquire point with `wlr_drm_syncobj_timeline_check(..., WAIT_FOR_SUBMIT, &ready)`; if not ready, arm `wlr_drm_syncobj_timeline_waiter_init` with `flags = 0`.
3. **Implicit dmabuf:** for each distinct plane fd, `poll(POLLIN, 0)`; if not readable, export a sync file with `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` and watch it on the event loop. On `ENOTTY`, poll a duplicate of the dmabuf fd.
4. **SHM:** never gate. Fold the existing explicit-SHM wait into the same structure.
5. Take the surface lock only if a wait was armed. Release from the top level of the event loop, never from inside an apply walk. On surface destroy, cancel without unlocking.
6. **Latch-time sweep:** at the start of the repaint callback, probe every outstanding gate with a zero timeout and release the ready ones. This removes the race where the timer and a just-signalled fence arrive in the same epoll batch.
7. **Timeout:** about one second per gate, well above a GPU-bound frame. On expiry, unlock, log, and stop gating that surface for five seconds. A short timeout would release unfinished 30 FPS frames and recreate the problem.
8. **Synchronised subsurfaces:** when a parent commits while a synchronised child's cached state still holds a gate, lock the parent too and release child then parent, so the tree still applies atomically.

Cached surface states apply strictly in order and lock counts compose (`types/wlr_compositor.c:942-987`), so this lock coexists with wlroots' own and with the FIFO branch's. Frame callbacks and presentation feedback travel with the held state, which is the right behaviour.

**When to gate.** Decide from a stable per-output mode, not from whether a timer happens to be armed when the commit arrives. Otherwise the decision flips from frame to frame with the client's render time. Gate a commit when the surface's pacing output is running the scheduler from 2.2 in timer mode. Bypass in two cases, where letting the kernel wait is faster:

- The output's last frame was an async flip of this surface and no tearing back-off is active. The kernel flips the instant the fence signals; gating would add a wake-up, a scene build and a commit. Being the tearing candidate is not enough: during back-off, or on a frame where the cursor changed, the flip is vsynced, and an unfinished buffer would hold the page-flip slot.
- The output has adaptive sync on, is running below its maximum rate, and its last frame was a scanout of this surface.

**Hazards.**

- A fence that depends on the buffer's own release. The same-buffer skip, the timeout and the cool-down cover it. KWin's equivalent has no timeout and hit this *(web: KDE bug 487728)*.
- A frame that finishes between the latch and the kernel's deadline now slips one refresh, where an in-fence wait would have caught it. The window is roughly the margin minus the render time.
- Intel GuC reportedly marks buffers readable late *(web, unconfirmed)*. If gating costs frames there, disable it per driver.
- On the NVIDIA proprietary driver, implicit fences are reportedly not populated, so the poll returns at once and gating does nothing. That is no worse than today, and that driver uses explicit sync.
- A client may hold about one more swapchain image.

**Proof.** A fixture in the style of `tests/integration/capture_fence_fixture.cpp` that wraps the waiter calls: commit A ready, commit B pending, force a frame, and assert the scene shows A, B is cached and holds the lock, and B's frame callback has not been sent. Then complete B and assert it is applied and both report "presented". Add tests for timeout, same-buffer recommit, a synchronised subsurface, the tearing bypass and destroy-while-gated.

### 2.2 Repaint scheduler: commit just before vblank

**Problem.** `output_frame` (`src/scene_bridge.cpp:2566-2584`) is attached straight to `output->events.frame` (`:2981`, `:2988`), which the DRM backend emits immediately after the page-flip event (`backend/drm/drm.c:2082-2086`). There is no repaint delay anywhere in Seaside. Under continuous damage every commit therefore happens at the start of a refresh. The hardware cursor position is read at commit time too (`backend/drm/atomic.c:545`), so cursor motion behaves the same way; this is not a separate cursor defect.

`frame_done` is sent right after the commit (`:2578-2580`), which is right after vblank. A client that renders in less than one refresh then commits mid-cycle, is latched at the next frame event and shown a refresh after that: about two refreshes from callback to scanout.

**Design.** Everything is in `src/`.

Per output: a `timerfd` on `CLOCK_MONOTONIC` armed with `TFD_TIMER_ABSTIME` and added through `wl_event_loop_add_fd`; `last_present_ns` and `refresh_ns`, updated only from presents flagged `HW_CLOCK | VSYNC`; separate margins for composed and scanout frames; and a ring of about 64 timing samples. libwayland's own timers take whole milliseconds, which is too coarse at 144 Hz and above.

**Deadline.** The flip timestamp marks the end of vblank, when scanout of the new frame starts *(upstream: `include/drm/drm_crtc.h:887-897`)*. So `V = last_present + refresh` predicts the start of scanout, and the hardware latches a flip one blanking interval earlier, at the start of vblank. A commit that reaches the hardware after that point is shown a refresh late: i915 holds back a commit that arrives within 100 µs of vblank, and amdgpu's worker sleeps through the vblank *(upstream)*. The commit deadline is therefore `D = V − b − m`, where `b = (vtotal − vdisplay) × htotal / clock` comes from `wlr_drm_mode_get_info` and `m` is the margin below. KWin and Mutter subtract the same blanking term *(upstream)*. The `m` in the latency model at the top of this document is `b + m` here.

On the `frame` event:

1. If the timer is armed or a repaint is already scheduled, return. While waiting, `frame_pending` is false, so wlroots emits further frame events; this coalesces them.
2. If nothing needs drawing, schedule the repaint at once and do not arm the timer. "Nothing" means `wlr_scene_output_needs_frame` is false and no gamma or adaptive-sync change is pending. The repaint then commits nothing and sends frame callbacks, as today, and an idle output stays idle with no timer wake-ups.
3. Schedule the repaint at once when any of these hold:
   - presents carry no hardware clock (headless and the integration tests keep today's behaviour);
   - the prediction is stale: more than a second since the last present, or after a mode, enable or adaptive-sync commit;
   - `max_render_time` is `off`;
   - a retry is pending;
   - this frame will be an async flip, by the same test as item 1.2.
4. **VRR:** the earliest possible scanout is `last_present + 1 / max refresh`. If that time minus `b + m` has passed, repaint now; otherwise arm the timer for it. Below the maximum rate this changes nothing; at or above it, it recovers the full gain. On amdgpu a flip may be programmed anywhere in the stretched vblank *(upstream)*, so a late commit there costs only its own lateness and a small fixed margin is enough. i915's VRR path needs checking on hardware.
5. **Fixed refresh:** take the nearest predicted `V` and its deadline `D`. If `D` is still at least 150 µs away, arm the timer for it. If `D` has passed but the deadline at the floor margin has not, repaint now and try for `V`; a scanout frame or a re-commit from 2.3 usually makes it, and a miss is no worse than today. Otherwise aim at the following refresh.

A frame on a tearing output that cannot be async, because the cursor changed or a back-off is active, goes through the timer like any other. Committed straight after the previous flip, it would hold the page-flip slot for most of a refresh and block the game's next async flip.

On the timer, schedule the repaint. The repaint is the idle callback from item 1.1, extended:

1. Run the gate sweep from 2.1.
2. Flush the focused clients, as in 1.1.
3. Run today's `output_frame` body unchanged: `before_frame`, `update_input_popups`, `commit_frame`, the counters and `wlr_scene_output_send_frame_done`. Skip if the output is disabled or `frame_pending` was set by an out-of-band commit.

**Frame callbacks stay at the latch point.** Callback-to-scanout becomes `P + m` for any client that renders within a refresh, and no client that renders in time ever misses. Sending at vblank would be about `m` better for fast clients and a whole refresh worse for slow ones. Item 3.7 recovers the remainder for fast clients.

**Margin.** Every limit here scales with the refresh period, because the same code has to work at 60 Hz and at 360 Hz, where `P` is 2.78 ms. The constants are starting points to tune from Phase 0 data.

- **Floor:** 1.0 ms, used for scanout frames and for re-commits from 2.3. It matches what ships elsewhere *(upstream)*: KWin uses the blanking time plus 1.0 ms plus an adaptive term, Mutter the blanking time plus the measured commit time plus 0.8 ms plus an adaptive term, and gamescope its draw time plus 1.65 ms. Weston's fixed 7 ms would give back the whole gain at 144 Hz.
- **Composed frames:** the floor plus the render estimate, which starts at 1.0 ms.
- **Cap:** `P / 2`, as KWin clamps its adaptive term *(upstream)*. At 360 Hz that is 1.39 ms, so the scheduler still gains about 1 ms at the cap.
- **Missed deadline:** if the present is more than `P / 2` after the target, set `m = min(1.5 m + 0.1 P, P / 2)`.
- **Samples:** otherwise add a sample of commit CPU time plus `wlr_scene_timer_get_duration_ns`, read at present time, because the GLES timer query is not ready earlier. Pass a `wlr_scene_timer` in `options.timer` at `:2432`; none is set today. On GLES this duration includes GPU queueing behind the game. Vulkan has no render timer in 0.20.2, so use CPU time and miss detection there.
- **Steady state:** `m = max(floor, p95 + 0.5 ms + wake jitter)`. Limit the decay by time, not by frame count, so that the margin halves no faster than once a second. A per-frame decay would run six times faster at 360 Hz than at 60 Hz and make the margin oscillate between a miss and the floor.
- **Fallback:** if more than 1% of frames miss over two seconds with `m` at its cap, switch that output to immediate commits, which is today's behaviour, report it, and try timer mode again after ten seconds.
- **Blur:** while blur is active on an output, bypass the scheduler or cap the margin. Its synchronous readback sits inside `commit_frame` (`:2413`) and cannot be bounded.

**Config.** `[render] max_render_time = "auto" | "off" | <ms>`, default `"auto"`.

**Also fix while here.** A failed commit sends no `frame_done` (`:2573-2575`) and schedules only one retry, so after two consecutive failures a callback-paced client stalls until new damage arrives. Send the callbacks on failure as well.

**What moves.** The `before_frame` resize pacing (`src/desktop.cpp:1211-1222`), `update_input_popups`, the snapshot frame counters and the `frame_state` status all move into the repaint. Retry paths that call `wlr_output_schedule_frame` (`:2542`, `:2554`, `:2557`, `:2560`) must bypass the timer. `CursorPacing` from item 1.8 releases its held move on the frame event; move that into the repaint, or motion staged between the frame event and the latch misses a commit that was about to happen. Doing so also removes its dependence on listener order. Capture, the commit and present checks in `src/tty_drm.cpp`, and trace recording are unaffected. `Specification/Research/PERFORMANCE.md:102` ("sends frame callbacks after output commits") still holds.

**Proof.** Callback-to-present in the extended benchmark falls from about 2 `P` to `P + m` with `missed_refreshes` no higher. Motion to cursor-present falls from about 1.5 `P` to 0.5 `P + m`. Add `deadline` and `latch` trace events with the target vblank and margin; add margin, misses and bypass reason to `seasidectl debug render`; add a unit test for the deadline predictor.

**What the drivers do near the deadline** *(upstream, kernels 6.8 and 6.18)*.

| Driver | Who programs the flip | Rule | Consequence |
|---|---|---|---|
| i915 and xe | A driver-private kernel worker at nice −20, after the buffer's fences signal | Must reach the hardware 100 µs before vblank starts; about 20 µs on the newer path from kernel 6.13 | The best-defined case. The worker ranks above normal tasks but below any real-time thread |
| amdgpu | A worker on the kernel's shared unbound queue, at normal priority | Must be programmed before vblank starts, or it sleeps in 1 ms steps until vblank ends. It also takes a lock shared with hotplug, panel self-refresh and the cursor | Under CPU saturation the worker competes with game threads, and nothing in user space can raise it. The margin has to absorb that |
| NVIDIA (open modules) | The compositor's own thread, inside the ioctl | Returns `EBUSY` while a flip is pending. The latch rules are inside the closed core and were not established | Item 1.4 covers the whole commit. KWin's source notes that its own deadline handling does not work on NVIDIA |

Item 1.4 is a prerequisite for this item under CPU load. A `timerfd` has no timer slack, but a normal-priority thread on a busy CPU can wait out another task's time slice, up to about 2.8 ms *(upstream)*, which is longer than the margin. KWin runs its commit thread at real-time priority for the same reason.

**Open questions for the reference machine (amdgpu, 360 Hz).**

- The time from the ioctl to the flip being programmed, idle and under `stress-ng`. No published figures were found. At 360 Hz this number decides whether timer mode stays on.
- Timer wake jitter while a game runs, with and without item 1.4.
- The blanking time `b` of the 360 Hz mode in use.
- That a tearing flip under adaptive sync behaves as item 1.10 describes: no tear line below 360 FPS, one above.

Not testable on that machine: NVIDIA's latch point and what a late commit does there, and i915 under VRR. Timer mode on those drivers needs its own hardware pass before it is trusted.

**Where this can make things worse.**

- An underestimated margin. A missed deadline shows that frame a whole refresh late, and occasional misses give uneven pacing, which is more visible than a constant delay. The fallback rule above exists for this.
- A composed game on a saturated GPU with no high-priority context. Compositor work queues behind the game, the margin climbs to its cap, and the output falls back to immediate mode, which is today's behaviour. Item 3.4 is the fix; bring it forward if Phase 0 shows this case.
- Two outputs whose deadlines collide on the one thread.

### 2.3 Frames with no damage re-commit the front buffer

**Problem.** `wlr_scene_output_needs_frame` is true whenever `output->needs_frame` is set, even with no scene damage (`types/scene/wlr_scene.c:2183-2187`). A hardware cursor move sets it (`types/output/cursor.c:44`), and so does any surface commit that only requests a frame callback (`types/scene/surface.c:405-409`). On a composed output `wlr_scene_output_build_state` then acquires a swapchain buffer, runs a render pass over buffer-age damage and commits it with the render fence attached (`types/scene/wlr_scene.c:2486-2540`). Moving only the mouse on a static 144 Hz desktop costs 144 GPU submissions a second, and under GPU load each one can queue behind a game and make the cursor's flip miss vblank.

A commit with no buffer is not an alternative: it is a blocking KMS commit (`backend/drm/drm.c:955-956`). `needs_frame` is a single flag that only a real commit clears (`types/output/output.c:776`), so skipping the commit is not an alternative either.

**Design.** For composed outputs only, and only in `src/`.

Keep `view->front`, a `wlr_buffer_lock` on the buffer from the last successful composed commit. In `commit_frame`, after `prepare_blur`, take the fast path when all of these hold:

- `output->needs_frame` is set, and both the scene's pending commit damage and the damage ring's current region are empty
- no gamma or night-light change is pending, and no retry is pending
- a new `view->rebuild` flag is clear
- the last commit was composed and `front` still belongs to the output's swapchain

Then commit a state carrying `front`, an empty damage region and a fresh output signal point, with no wait timeline and `tearing_page_flip` false. On failure, drop `front`, set `rebuild` and fall through to the normal build in the same call.

- The DRM backend reuses the framebuffer cached on the buffer, and the commit is non-blocking with a page-flip event because it carries a buffer.
- The damage ring's buffer-age history only rotates inside `build_state` (`types/scene/wlr_scene.c:2540`). Damage added between frames goes to the ring's current region, which the fast path requires to be empty, so skipping the build leaves the ring consistent.
- The static `on_output_commit` and `on_output_present` pair in `src/tty_drm.cpp:546-613` needs only a buffer commit and a matching `commit_seq`, so cursor verification works unchanged.
- Send frame callbacks as now.

Drop `front` on a scanout commit, a failed commit, an output commit that changes enable, mode, render format, transform or scale, and on output destroy. Set `rebuild` wherever Seaside changes scanout eligibility without damage: the render-policy change at `src/scene_bridge.cpp:2846`, the blur toggle at `:2871`, `set_direct_scanout` at `src/tty_drm.cpp:1444`, and the capture lock release at `src/output_capture.cpp:143`.

Give these frames the scanout margin in 2.2, since they do no rendering. They are always synchronous flips, so on an output with a tearing candidate they go through the timer, as 2.2 describes.

**Do not apply this to direct scanout.** Re-committing a client buffer without a new release point would signal the old one while the buffer is still on screen, so an explicit-sync client could render into a buffer being scanned out. That path is already cheap.

**Proof.** The headless backend accepts cursor moves as no-ops, so `wlr_output_cursor_move` produces exactly a damage-free `needs_frame`. In `tests/integration/headless.cpp`: N cursor moves on a static scene yield N commits that all carry the same buffer pointer, no `output_sample` event, and the `reused` flag in the frame observer. Then damage a surface and assert a different buffer with correct pixels. Mode change, disable and format change must not reuse. `tests/integration/scanout_release.cpp` still gets a fresh release point per cursor-only frame.

**Gain.** GPU submissions on a static composed output with the mouse moving go to zero, and the cursor no longer waits on a compositor job queued behind a game on another output.

**What it cannot fix.** The cursor over a composed game on the same output. Every frame there carries damage, so the cursor stays tied to the game's render. Items 2.2 and 3.4 are the levers for that.

### 2.4 Hand client cursor surfaces to wlroots as textures

**Problem.** `TtyDrm::set_cursor_surface` (`src/tty_drm.cpp:1708-1728`) calls `copy_cursor_surface` (`:201-264`), which reads the client's pixels back to the CPU behind a `glFinish()`, converts and optionally scales them on the CPU, then hands a CPU buffer to `wlr_output_cursor_set_buffer`, which uploads it and renders it into the cursor swapchain again. Under a saturated GPU the `glFinish()` waits for queued work in the compositor's context. Clients that use `wp_cursor_shape_v1` never hit this; anything through Xwayland, SDL custom cursors and animated cursors do.

The readback exists because wlroots' public API only takes a buffer. The texture path, `output_cursor_set_texture`, is private (`include/types/wlr_output.h:20`).

**Fix.** A small wlroots patch exports that function. Pass the surface's texture, source box, logical size, transform and acquire timeline, as `types/wlr_cursor.c:558-580` does. Seaside then:

- stores the surface instead of a buffer, re-sets the cursor on each commit and clears it on surface destroy, since the texture is borrowed
- signals the syncobj release point as `types/wlr_cursor.c:582-586` does
- drops `scale_cursor_buffer` and the 64-pixel cap in favour of wlroots' cursor sizes, which also fixes HiDPI cursors being upscaled with nearest-neighbour filtering
- re-tests `capture_window_cursor` (`src/scene_bridge.cpp:1256-1293`), which already inverts the cursor transform but has only ever seen the normal one

Keep the CPU path for Seaside's built-in and xcursor images.

**Proof.** With a client that sets a surface cursor every frame, the `set_cursor_surface` span stays in microseconds under a GPU-saturating load, and no `glFinish` or `glReadPixels` is called.

### 2.5 Keep fullscreen stable across focus changes

**Problem.** Three things happen when a fullscreen game gains or loses the top of its output:

- `has_fullscreen` follows local focus (`src/window_manager.cpp:906-907`). One alt-tab or a pop-up over the game turns fullscreen off for the output, which un-hides panels, composites the game, toggles VRR and ends the tearing candidate.
- Under fullscreen the layer work area becomes the whole output (`src/layer_scene.cpp:238`), which triggers `WindowManager::update_output` and `update_layout_areas` (`src/window_manager.cpp:329-337`). The placement that follows sends size configures to every managed window, visible or not; `src/scene_bridge.cpp:3319-3331` has no visibility check. Those clients re-render just as the game starts.
- Any layer-shell change arranges every output and runs a full `Desktop::project()` (`src/layer_scene.cpp:273-283`, `src/desktop.cpp:256-263`), even for a notification that is hidden on the fullscreen output.

**Fix.**

1. Compute tile work areas as if fullscreen were off, and only hide the layers. Tiled windows then keep their size across fullscreen transitions. This needs two changes in `arrange_output`: the work-area override at `src/layer_scene.cpp:238`, and the edge reservation at `:231-233`, which today skips layers that fullscreen has hidden.
2. Do not send size configures to windows on hidden workspaces; send them when the workspace is shown.
3. On a layer change, arrange only that layer's output, and call `changed` only if the output's work area changed and the layer is not hidden by fullscreen.
4. Stop deriving everything from focus. `has_fullscreen` gates four things at once: layer visibility, the work area, the adaptive-sync request and the tearing candidate. Windows and Hyprland keep these apart, and neither ties the fast path to keyboard focus:

   | | Game window when something else is focused or drawn above | Scanout and tearing | VRR | Panels |
   |---|---|---|---|---|
   | Windows, flip-model fullscreen *(web: Microsoft Learn, DirectX blog)* | Stays in place with no mode change | Direct flip while nothing is above it, composition otherwise, switched without the game noticing. With overlay planes the game can keep its direct flip under an overlay | Not stated by Microsoft | The taskbar returns when the game is not the active window |
   | Hyprland 0.57 *(upstream)* | Stays fullscreen under floating windows, dialogs, pop-ups and notifications. A tiled window taking focus ends fullscreen by default (`misc:on_focus_under_fullscreen = 2`; `0` refuses the focus instead) | Whenever the game is the only thing visible on the output | Follows the fullscreen state, not focus or visibility | Hidden while fullscreen |
   | Seaside today | Keeps its fullscreen size (`src/window_manager.cpp:898-908`) | End when any window outside the game's own tree takes focus | Ends with them, through a blocking commit | Return, and every tiled window is resized |

   Recommended policy, pending the owner's decision:

   - The game keeps its fullscreen size under any other window, as today.
   - Scanout and tearing are decided per frame by whether the game is the only thing visible on the output. wlroots' scene already decides scanout that way; make `tearing_candidate` do the same instead of following the output's fullscreen flag.
   - Panels and the adaptive-sync request follow "the fullscreen view is topmost and focused", which is the Windows taskbar rule. After fixes 1–3 and item 1.7 that transition sends no configure and makes no blocking commit. Key `CursorPacing` the same way, or the cursor is held back by up to 18 ms while the user works in the window above.

   Two alternatives: keep panels hidden and adaptive sync on under any window, as Hyprland does for floating windows; or end fullscreen and re-tile the game when a tiled window takes focus, as Hyprland does by default. The second resizes the game on every alt-tab.

   Already right and worth keeping: activation requests only mark a window as wanting attention and never take focus from the game (`src/scene_bridge.cpp:2681-2695`), and layer surfaces without exclusive keyboard focus stay hidden over a fullscreen game (`src/layer_scene.cpp:112-114`), so a notification cannot knock the game off scanout.

**Proof.** A headless test: entering and leaving fullscreen with eight tiled windows on two workspaces sends no configure to any other window. A notification mapped on a fullscreen output triggers no projection.

**Gain.** Removes a burst of configures and re-renders on every fullscreen transition and alt-tab. Largest item in the window-management area.

## Phase 3 — Scanout hit rate, protocols and conditional paths

Two items here decide whether Phase 2's gain reaches particular users, and should be brought forward when Phase 0 shows they apply:

- **3.1** for anyone who captures or streams while playing. With a capture session open, every frame is composited and tearing is off, so the game rows of the latency table do not hold.
- **3.4** for composed games on a saturated GPU, where the scheduler's margin depends on the compositor's GPU priority.

Item 3.3 must follow 2.2, because its barrier and timing changes assume the latch point.

### 3.1 Capture without disabling scanout

**Problem.** `update_render_lock` (`src/output_capture.cpp:130-146`) holds `wlr_output_lock_attach_render` for the lifetime of any `ext-image-copy-capture` output session, even while idle, and for each legacy screencopy frame plus 250 ms. The lock disables direct scanout (`types/output/output.c:1003-1006`) and tearing (`src/scene_bridge.cpp:2148`). With OBS or a Discord share open, every game frame is composited and vsynced.

**Fix.** Remove the session lock. In `copy_frame`, when the presented buffer is a client scanout buffer, draw it with its source and destination boxes into the capture buffer in one render pass, and fold the cursor into the same pass. `on_output_commit` already locks `state->buffer` (`src/output_capture.cpp:351-354`) and copies at present. `wlr_ext_image_copy_capture_frame_v1_copy_buffer` rejects a size mismatch, hence the custom pass. Keep the lock for legacy SHM screencopy only.

The copy must also hold the client's buffer against release. The DRM backend signals a scanout buffer's release point at the next flip (`backend/drm/drm.c:2040-2049`), while the capture pass may still be queued on the GPU behind the game. A `wlr_buffer` lock does not delay a syncobj release, so an explicit-sync client could render into a buffer the capture is still reading. Add the capture pass's completion as a release point on the buffer's sync state before the flip can signal it, using the release-merger machinery in `src/wlroots_bridge.cpp`. Until that exists, skip the scanout copy for explicit-sync buffers and compose that frame.

Also skip the cursor-composite pass when the cursor is the transparent image or hidden by a pointer lock. Today the check at `src/output_capture.cpp:287` only tests `visible && texture`, and Seaside keeps a transparent cursor "visible" while locked.

**Proof.** `seasidectl debug render` shows `presentation_mode: scanout` with a capture session running. Extend `tests/integration/output_capture.cpp` to assert `attach_render_locks == 0` during a session and matching pixels.

**Scanout conditions on `main`,** for reference when `presentation_mode` is `composed`:

| Condition | Where | Avoidable | How common |
|---|---|---|---|
| Capture session or screencopy frame | `src/output_capture.cpp:130-146` | Yes, this item | Very common |
| Focused window or dialog over the game | `src/window_manager.cpp:906-907` | Policy, item 2.5 | Common |
| Always-on-top window, exclusive-keyboard layer, popup, drag icon, IME popup | scene trees | No | Occasional |
| Subsurface that does not cover an opaque parent | single-plane scanout in wlroots | Needs overlay planes | Wine's Wayland driver, video players |
| Fullscreen rect visible under fractional scale | `types/scene/wlr_scene.c:1941`; `src/scene_bridge.cpp:3273` | Yes, item 3.2 | Fractional scale with letterboxed or translucent content |
| Blurred window visible above the game | `src/scene_bridge.cpp:2416-2420` | Partly, item 3.8 | Opt-in |
| Output transform differs from the buffer's | `types/scene/wlr_scene.c:2110-2116` | Hint already sent | Rotated monitors |
| Scale, viewport or crop | DRM test decides | Driver-dependent | Emulated modes, upscaled games |
| Format or modifier not on the primary plane | `wlr_output_test_state` | Scanout feedback already sent | Clients adapt in about 30 frames |
| `render.direct_scanout = false` | config | Config | Rare |

Not breakers: night light (a KMS gamma table, not a shader), borders (disabled when fullscreen), explicit sync (passed through), and software cursors (Seaside rejects outputs without a hardware cursor).

### 3.2 Fullscreen background under fractional scale

**Problem.** Under fractional scale wlroots stops omitting a black rect once the render list is non-empty (`types/scene/wlr_scene.c:1941-1942`). The fullscreen background rect (`src/scene_bridge.cpp:3273-3289`) then stays in the list whenever the game leaves part of it visible: letterboxed, aspect-fitted or translucent content. Two entries means no scanout. When the game's buffer is opaque and covers the output the rect is already culled, so nothing is lost in that case.

The rect also occludes the windows underneath, which is what stops them being rendered and receiving frame callbacks. Removing it outright would cost frame rate.

**Fix.** Patch wlroots to allow scanout when the render list is the candidate buffer plus an opaque black rect that covers the output. Alternatively, disable the rect once the client has committed a fullscreen-sized opaque buffer and disable the nodes under the fullscreen view on that output in its place.

**Proof.** A projection test at scale 1.25 with a letterboxed buffer reports scanout.

### 3.3 Land `wp_fifo_v1` and `wp_commit_timing_v1`

**Why.** Neither is in wlroots 0.20.2. Without `wp_fifo_v1`:

- SDL3 falls back to Xwayland "for GPU performance reasons" on any compositor that lacks it *(upstream: `SDL_waylandvideo.c`)*, so SDL3 games take the bridge path today.
- Mesa's Vulkan WSI paces FIFO presentation on frame callbacks and raises the minimum image count *(upstream: `wsi_common_wayland.c`)*.

This is a path-selection and correctness change, not a latency fix: mailbox and immediate modes never use it, and Xwayland uses neither protocol. It may even add latency for vsynced FIFO games. With the protocol present, Mesa no longer blocks in present on the frame callback, and bounds the queue only through the smaller image count *(upstream)*. Measure FIFO-mode latency before and after with the Phase 0 tooling.

**State of `origin/perf/06-vulkan-fifo`.** Six commits and about 2,450 lines: `src/surface_fifo.cpp`, `src/commit_timing.cpp`, `src/subsurface_snapshot.cpp` and tests. `git merge-tree` conflicts only in `meson.build` and `tests/integration/part4.cpp`, but the changes to `commit_frame` need review against Phase 2.

**Changes needed before merging.**

1. Clear barriers at the latch point. The branch clears them on present; the protocol says immediately after the following latching deadline.
2. Release commit-timing targets at the latch against the predicted vblank, in place of the branch's millisecond-rounded timer.
3. Gate tearing per surface. The branch disables tearing whenever any barrier is armed on the output. With `tearing = "always"` from item 1.10 that would switch forced tearing off for every FIFO game. For the tearing window, ignore its barrier and its commit-timing targets instead, as Hyprland does *(upstream)*.
4. Add an export from item 2.1's gate, for example `seaside_ready_gate_holds(surface, seq)`, so the branch's subsurface code treats the gate as a notification source. Otherwise a gated child in a paced tree falls into the branch's 8 ms polling fallback.
5. Optionally add a wlroots signal on the final `wlr_surface_unlock_cached`, which removes that polling class entirely.
6. Release the waiting commit before the next repaint. The branch clears the barrier on present but releases the commit from an idle callback (`surface_fifo.cpp:41-48`), and the frame handler runs first. If anything else needs a frame at that moment, such as a visible cursor move, the compositor commits without the game's frame and the game drops to half rate. Item 1.1's deferred repaint runs after that idle callback and fixes the order; add a headless test with continuous cursor damage to hold it.

**Proof.** An SDL3 probe reports the `wayland` video driver with no fifo fallback message, and the Vulkan surface's minimum image count is 3.

### 3.4 GPU context priority through `CAP_SYS_NICE`

**Why.** wlroots requests a high-priority EGL context (`render/egl.c:416-451`). amdgpu, i915 and xe grant it only with `CAP_SYS_NICE` *(upstream)*. DRM master would do on amdgpu, but the renderer never uses the master fd. High priority helps only when the compositor does GPU work under GPU saturation: composed games, capture, cursor image changes. It does nothing for direct scanout or cursor-plane moves.

**Blockers.** A file capability puts the process in secure-execution mode for its whole lifetime, even after the capability is dropped. Fix these first:

1. **Portals would not start.** The activation helper is a re-exec of `/proc/self/exe --activation-environment` (`src/session_activation.cpp:183`, `:234`) that calls `sd_bus_open_user` (`src/session_environment.cpp:99`). sd-bus reads the bus address and `XDG_RUNTIME_DIR` through `secure_getenv` *(upstream)*, which returns nothing in this mode. Pass an explicit `unix:path=/run/user/<uid>/bus`, and drop capabilities at the top of `main()` in the `--activation-environment` and `--browser-query` helper modes.
2. **Overlays would break.** glibc strips `LD_PRELOAD`, `LD_LIBRARY_PATH` and others from the environment, and every launched program inherits the stripped copy. When `getauxval(AT_SECURE)` is set, re-read `/proc/self/environ` and restore those variables in the child environment only.
3. **User keyboard layouts would vanish.** Pass `XKB_CONTEXT_NO_SECURE_GETENV` at `src/tty_input.cpp:1661` and `src/automation.cpp:77`.

**Then.** Package `cap_sys_nice=ep`, exactly; `eip` leaks to children. Arch: an install script running `setcap`, in both PKGBUILDs. Fedora: `%caps(cap_sys_nice=ep)`. Ubuntu: a `postinst` and `libcap2-bin`. The capability is needed while `TtyDrm::create` builds the GPU context, and it also lets item 1.4's direct scheduling call succeed without rtkit. Once both have run, clear all capabilities and the ambient set and call `prctl(PR_SET_DUMPABLE, 1)` to restore debugging and core dumps. Do not set `NO_NEW_PRIVS`; children inherit it and it breaks `sudo`. Nothing is spawned before that point.

The Vulkan renderer logs its priority result at debug level only; a small wlroots patch that records it is needed to report it.

**Proof.** `gpu_priority: high` in `seasidectl debug render`, portals start, MangoHud loads in a game, and a custom xkb layout still applies.

### 3.5 Bridge patch: proxy the globals Xwayland binds

The bridge is xwayland-satellite 0.8.3 at `b83eab9` with two local patches. It adds one process hop and no frame: buffers are forwarded by fd without copying and events one for one. It does not offer Xwayland `wp_viewporter`, keyboard-shortcuts-inhibit, `xwayland-keyboard-grab` or pointer-gestures, all of which Xwayland binds *(upstream)*. Without the viewporter, Xwayland's resolution-change emulation is probably unavailable, so an X11 game cannot render below native resolution and be scaled up. Confirm that first; if so, add the proxying in the style of `packaging/xwayland-bridge/tearing-control.patch`.

**Proof.** The bridge's two-socket check lists each new global, and an X11 game that sets a lower mode fills the screen.

### 3.6 Implement `wp_pointer_warp_v1`

Wine's Wayland driver and SDL3 bind it *(upstream)*. It is a correctness item for native clients. X11 games need item 1.6, not this.

### 3.7 Per-surface frame-callback timing

After 2.2 a callback-paced client sees `P + m`. For a client that renders in `r`, the floor is `r + m`. Track each surface's 95th-percentile callback-to-commit time and send its callback at `V_next − m − (p95 + 1 ms)`, falling back to the latch point when the estimate is unstable. Sway offers this as a per-view setting *(web)*. Do this only once 2.2 is measured and stable; a render-time spike costs a full refresh.

### 3.8 Backdrop blur

Blur is off by default, and with it off the cost is one listener call per commit. None of this helps a default user.

With blur on:

- **Scanout and tearing** are blocked on an output only while a patch is actually applied there (`src/scene_bridge.cpp:2413-2420`, `:2487`). An opaque fullscreen game hides the windows beneath it, so it is unaffected. A translucent always-on-top window above the game, or a windowed game whose buffer has alpha and no opaque region, is affected.
- **The readback is synchronous.** `glMapBufferRange(GL_MAP_READ_BIT)` runs inside `commit_frame` (`src/scene_blur_gles.cpp:223-229`) and waits for the sampled client's frame to finish on the GPU. Each backdrop change also allocates a buffer (`src/scene_blur.cpp:521-523`) and re-uploads the result.
- **Other outputs redraw every vblank.** `invalidate_blur` (`src/scene_bridge.cpp:361-377`) wakes every blur-active output on every surface commit anywhere. `wlr_output_schedule_frame` coalesces, so the cost is one redraw and page flip per vblank on that output, not one per game frame.

**Cheap subset.**

1. Wake an output only when the committing surface is among those sampled in its last backdrop pass, or its node box intersects one of that output's sample boxes.
2. When a wake finds the backdrop unchanged and there is no other damage, do not commit. Item 2.3 already turns this into a front-buffer re-commit.
3. Allocate the downsampled target once per patch geometry, and drop the `memcmp` at `src/scene_blur.cpp:718` in favour of the existing version check.
4. Apply blur only to surfaces that opt in, or never behind a window that covers the output. Today every window with non-opaque coverage gets a patch (`src/scene_bridge.cpp:2234-2248`), client-side shadows included.

**Rewrite, last.** Keep the backdrop on the GPU: composite into a persistent buffer, run a fragment-shader blur between two buffers through `wlr_gles2_renderer_get_buffer_fbo()` inside wlroots' EGL context, and present the result with `wlr_scene_buffer_set_buffer_with_damage`. About 300–500 lines, with no wlroots patch. Vulkan has no public custom-shader hook, so it keeps the CPU path or disables blur with a status reason.

### 3.9 Smaller items

Each is verified in the code and small. Do them when touching the area.

| Item | Where | Change |
|---|---|---|
| Window capture is paced by a fixed 16 ms timer and sends early frame callbacks to the captured window | `src/window_capture.cpp:104-108`, `:583-585` | Take the period from the output's refresh rate, and skip the early callbacks for a surface that is visible on an output |
| One IPC peer may use the loop for 1 ms a turn | `src/ipc.cpp:31-32`, `:436` | Shorten the slice to about 200 µs, or serve IPC after the repaint |
| The scanout-format feedback debounce is counted in frames | `src/scene_bridge.cpp:770`; `types/scene/wlr_scene.c:31` | Count time instead, about 500 ms, so a brief overlay does not flip a client's format at high refresh rates |
| Release points registered twice per explicit-sync surface per frame | `types/scene/surface.c:205-209` and `src/scene_bridge.cpp:2281-2283`, `:2460-2463` | Skip Seaside's add when the merger is the surface's own and the output is its pacing output. Saves an ioctl and a loop wakeup per frame |
| Whole-scene walk on viewport commits | `src/scene_bridge.cpp:1044-1067` | Fix the truncating intersection at `types/scene/wlr_scene.c:995-996` in the wlroots patch with a floor and ceil box widened by one texel, then delete the walk. Microseconds per commit |
| Parent lookup walks every view on each commit | `emit_window`, `src/scene_bridge.cpp:1225` | Use the parent's `base->data` |
| Projected fullscreen re-projects the whole view on each subsurface commit | `src/scene_bridge.cpp:718-722` | Update only the committing surface |
| Move drags project on every raw pointer event | `Desktop::motion`, `src/desktop.cpp:1194` | Pace like resize drags, keeping the first step immediate. CPU only: no configures, IPC or hit-tests are sent per event today |
| A floating window that resizes itself triggers a full projection per commit | `src/desktop.cpp:746-747`, `:797` | Use a subtree projection unless size limits changed |
| Every projection re-arms the idle timer and sends an empty `wl_pointer.frame` | `src/idle_power.cpp:197-201`; `src/desktop.cpp:362-364` | Covered for the frame by 1.5; coalesce the timer |
| Window capture hit-tests on every pointer move | `src/window_capture.cpp:916-927` | Cache the hovered window per frame |
| Window capture is paced by a fixed 16 ms timer | `src/window_capture.cpp:105-108` | Pace from the output's present |
| Wallpaper uploaded once per output at full resolution | `seaside_scene_add_output`, `src/scene_bridge.cpp:2962` | Pre-scale on the worker per output, or share one texture. One-time hitch of 10–40 ms per output |
| Periodic wakeups during play | `src/session_entry.cpp:1495-1558` (100 ms tick); `src/session_preferences.cpp:437-457` (3 s poll); portal retries | Make event-driven, or pause under fullscreen |
| One large IPC reply can exceed the 1 ms slice | `src/ipc.cpp:435-476` | Cache serialised icons |
| Legacy screencopy reads pixels synchronously | `src/legacy_capture.cpp:341-367` | Rebase `origin/perf/05-capture-dmabuf` after 3.1. It conflicts semantically with main's idle-lock design and saves capture cost only |
| Applications share the compositor's cgroup | `src/session_entry.cpp:212-245`; `src/satellite.cpp:298-367` | Evaluate launching them in `app-*.scope` units as the portals are, so the compositor competes at cgroup level. Check that the `cpu` controller is delegated first |
| The Xwayland bridge and Xwayland run at normal priority | `src/satellite.cpp:298-367` | Evaluate a raised nice level through rtkit's `MakeThreadHighPriority`, after measuring by hand with `renice`. Never real-time |
| Only one GPU is opened | `find_primary_device`, `src/tty_drm.cpp:720-733` | Outputs wired to a second GPU are never driven, and offloaded games pay a cross-device copy. Document `WLR_DRM_DEVICES` to choose the device now. Multi-GPU support is a separate project, outside this plan, on branch `feature/multi-gpu` |
| Children inherit the compositor's stdout and stderr, which is the VT | `src/session_entry.cpp:236` | Redirect to the journal |
| Assertions stay on in every package; optimisation differs per distribution | `meson.build:9`; packaging | Measure before changing. Show the build type in `--version` |
| Relative-motion timestamps truncated to milliseconds | `backend/libinput/pointer.c:32`; `src/tty_input.cpp:1061` | wlroots patch adding `time_usec`. Xwayland and Wine ignore the field, so only native SDL3 benefits |
| Clicking the already-focused window runs a full projection first | `Desktop::button`, `src/desktop.cpp:1088-1164` | Optional. Costs 1.5 µs at 8 windows and about 20 µs at 128 by the project's own benchmarks |

## Until the fixes land

Settings that matter on the current build:

- **Close capture sessions while playing.** Any OBS, Discord or portal capture of the gaming output composites every frame and disables tearing.
- **Keep the game focused.** A pop-up or a window focused over the game drops fullscreen for that output.
- **Leave blur off**, which is the default.
- **Adaptive sync** defaults to `"off"`. `"fullscreen"` works, but each fullscreen transition blocks the main loop for a refresh or two until item 1.7 lands. With it on, cap the game a few frames a second below the display's maximum, so that frames are shown as they arrive.
- **Tearing on AMD** needs kernel 6.11–6.14, or 6.17.3 and later, until the patch in item 1.3 lands and extends that to every kernel from 6.11. Even then it switches off for the session at the first rejected flip, until item 1.2 lands.
- **Turn vsync off in the game.** `allow_tearing` only permits tearing that the game requests. Vulkan games through Xwayland request it when their own vsync setting is off; OpenGL games through Xwayland never do *(upstream)*, and stay vsynced until item 1.10 lands.
- **Dual-mode monitors.** `auto` picks the highest refresh rate at the preferred resolution. If the high rate exists only at a lower resolution, set `[monitors] resolution` and `refresh_rate`.
- **Render queue depth is the game's to limit.** The default DXGI frame latency is 3 on both Windows and Linux. Options: `DXVK_CONFIG="dxgi.maxFrameLatency = 1"`, in-game Reflex through dxvk-nvapi on NVIDIA, RADV's `VK_AMD_anti_lag`, or a frame cap a few percent below what the GPU can sustain.
- **Do not export `SDL_VIDEO_DRIVER` or `PROTON_ENABLE_WAYLAND` globally.** Set them per game to compare; a global setting breaks titles that cannot run on Wayland.

## Removed from the draft

| Draft claim or fix | Why it was removed |
|---|---|
| Suppress `wl_pointer.frame` while the pointer is locked | That frame closes the relative-motion group. Xwayland and SDL3 dispatch relative motion only when it arrives, so removing it would delay or lose mouse input in Proton games |
| `DRM_MODE_ATOMIC_ASYNC_UPDATE` cursor commits that do not consume the page-flip slot | The flag does not exist in the kernel interface. A non-blocking atomic commit always occupies the slot |
| Cursor-only commits with no buffer | A buffer-less commit is blocking in wlroots 0.20.2. Replaced by item 2.3 |
| Disable the fullscreen background when the buffer is opaque and covers the output | The rect is already culled in that case, so this does nothing. Replaced by item 3.2 |
| `glFinish` in `mark_sampled` and `finish_failed_gles_pass`, and the infinite syncobj wait in `wait_for_render`, as steady-state stalls | All three run only on error paths. The `glFinish` inside wlroots' pixel readback is a separate, real cost; see items 2.4 and 3.8 |
| "Triple-IPC hop" through the Xwayland bridge costing one to two refreshes | The bridge adds one process hop and no frame, with zero-copy buffers |
| Evaluate embedding `wlr_xwayland` | It would mean writing an X window manager to save one sub-100 µs hop |
| Click path adds "+1.0–1.5 refresh cycles" | It adds microseconds. Locked and confined pointers skip it entirely |
| Scene walk on viewport commits causes "5–40+ ms spikes" | It visits enabled nodes only and costs microseconds. The proposed `wlr_addon` lookup does not exist |
| Replace the global `wl_protocol_logger` for performance | It costs about 10–30 ns per request |
| Blur causes "300 Hz wakeups" and "tens of ms" stalls; a borderless game loses scanout | Wakeups coalesce to one per vblank, the stall is unmeasured, and an opaque fullscreen game is unaffected |
| `get_pointer_cursor` removes the capture cursor pass | It only makes cursor sessions inert. The pass is driven by sessions that ask for the cursor |
| Content-type `game` for low-latency display modes | wlroots hard-codes the property, the kernel property is HDMI-only and is not ALLM, and amdgpu never attaches it |
| "Two fresher frames sit queued"; Seaside "latches whatever buffer was already finished" | The scene keeps only the newest buffer, and it latches the last committed buffer whether or not it is finished |
| VRR and tearing bypass "flip as soon as ready" | Wrong above the maximum refresh rate. Replaced by the earliest-flip deadline in item 2.2 |
| Move `frame_done` to "the latch point, or present" | Decided: the latch point |
| Tearing rejection drops a frame; `fb_damage_clips` causes rejection | The frame is re-rendered and delayed. Damage clips are exempt from kernel 6.11 |
| Test with `wlr_output_test_state` before each tearing flip | Adds an ioctl to every successful frame for no benefit |
| Compositor priority as "critical, +1–2 refresh cycles"; `dwm.exe` at real-time priority | It removes milliseconds of jitter under CPU saturation. The Windows claim was unverified |
| Ambient capabilities through PAM or systemd | Seaside starts from a TTY shell, and `pam_cap` would give the capability to every process in the login |
| `DXVK_MAX_FRAME_LATENCY=1`; Windows caps the render queue at one frame | No such variable. Reflex and Anti-Lag are opt-in on both platforms |
| `seasidectl trace export /tmp/seaside-trace.json`; `tearing_reason` in `debug render` | Export takes no path and writes JSONL. The tearing reason is in `seasidectl outputs` |
| Microsecond timestamps "degrade engines" | Xwayland and Wine ignore the field. Kept as a low-priority row in 3.9 |
| Devices without a flat acceleration profile | Confirmed in code and irrelevant in practice |

## Checked and fine

So that later work does not chase these:

- **Nothing is published over IPC per frame or per pointer motion.** Publication is a diff that sends only on state change.
- **Nothing blocks the main thread in steady state.** D-Bus is asynchronous throughout, file writes and fsync run on workers, and the work queue never makes the main thread wait.
- **Occlusion works.** Windows under an opaque fullscreen window are not rendered and receive no frame callbacks; hidden workspaces are disabled nodes.
- **Damage tracking and buffer age are intact.** No debug flags are set.
- **Night light is a hardware gamma table,** committed only on change, with no shader pass.
- **There are no shadows, rounded corners, dimming or animations,** and no continuous repaint timers. Borders are four scene rects, disabled when fullscreen.
- **Outputs are independent** apart from the blur wake-up in 3.8: no shared dirty flag, and damage is clipped per output.
- **The keyboard path is short:** binding lookup, xkb update and delivery, with no IPC, projection or allocation.
- **Seaside never falls back to a software cursor.** It rejects outputs without a hardware cursor plane.
- **Per-surface dmabuf feedback with a scanout tranche is sent,** and output-side explicit sync is on whenever the backend and renderer support timelines.
- **Seaside sets no SDL, Qt, Mesa or Proton environment variables** for clients, and nothing that throttles games.
- **There are no log calls on per-frame or per-input paths.**
