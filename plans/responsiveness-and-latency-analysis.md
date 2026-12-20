# Seaside Responsiveness & Input-to-Photon Latency Root-Cause Analysis and Remediation Plan

## Executive Summary

Why does Seaside on Arch Linux produce **higher average FPS in games** than Windows while feeling **less responsive** in both **general desktop cursor movement** and **in-game input**?

**Throughput (FPS) and latency (input-to-photon delay) are different metrics.** A compositor or GPU pipeline can achieve higher frame throughput while holding frames longer in flight, latching stale frames early in the refresh cycle, locking the KMS page-flip slot on mouse movement, starving its own event loop under 100% GPU/CPU load, or adding IPC and synchronous readback stalls.

Our code audit of Seaside `v1.4.0` (`main` @ `39bf29e`) and its vendored `wlroots 0.20.2` uncovered **11 verified compositor root causes** across four tiers, plus **3 Linux/Arch runtime interaction factors** that amplify them.

### Quick Diagnostic Matrix: What Causes What

| Symptom | Primary Root Causes in Seaside | Estimated Added Latency / Jitter |
|---|---|---|
| **Desktop cursor feels heavy / floaty / delayed vs Windows** | **#1** Immediate frame commit at $T_0$ (zero late-latching / repaint delay)<br>**#2** Cursor moves force full `WLR_OUTPUT_STATE_BUFFER` commits and lock `frame_pending`<br>**#6** Synchronous `wlr_texture_read_pixels()` GPU→CPU stalls on cursor surface updates<br>**#7** Full `Desktop::project()` runs synchronously *before* mouse clicks are delivered | **+1.0 to 1.5 refresh cycles** (~7–10 ms @ 144 Hz; ~17–25 ms @ 60 Hz) + multi-ms GPU readback hitches on cursor shape changes & clicks |
| **High-FPS games feel sluggish vs lower-FPS Windows** | **#1** Immediate $T_0$ latch throws away fresher frames rendered during the refresh interval + premature `wl_surface.frame`<br>**#3** No RT CPU priority (`SCHED_RR`) & no `CAP_SYS_NICE` (GPU context silently falls back from `HIGH` to `MEDIUM` priority, starving compositing under 100% GPU load)<br>**#4** Fragile tearing permanently latches off on a single atomic/cursor rejection; missing `wp_fifo_manager_v1`<br>**#5** 4× scene hit-tests + 2× spurious `wl_pointer.frame` on *every* fullscreen game commit<br>**#8** Out-of-process `xwayland-satellite` triple-IPC hop + 1 ms quantized relative-pointer timestamps | **+1 to 2+ refresh cycles** (~7–30 ms+) + CPU/GPU queue starvation when game saturates GPU |
| **Stutter / hitches when blurring, capturing, resizing, or using 1–8 kHz mice** | **#5/#9** 2–4× hit-tests/poll, unthrottled move drags, full scene walk on `wp_viewport` commits, global `wl_protocol_logger`<br>**#10** Blur `glMapBufferRange(GL_MAP_READ_BIT)` / `read_pixels` GPU-drain stalls & cross-monitor frame storms<br>**#11** Monitor capture kills scanout & tearing; fractional-scale `fullscreen_background` breaks scanout; blocking VRR commits | **5–40+ ms spikes** under GPU load or multi-monitor capture/blur |

---

## Tier 1 — Primary Architectural Root Causes

### 1. Immediate Frame Commit at VBlank ($T_0$) & Idle (Zero Late-Latching) + Premature `wl_surface.frame`

**Scope:** Desktop cursor, desktop UI, and all non-tearing / VSync / mailbox / borderless games.
**Severity:** Critical (**+0.8 to 2.0 refresh cycles of latency**).

#### Verified Code Path
- `src/scene_bridge.cpp:2566-2584` (`output_frame`): Connected directly to `output->events.frame` (`src/scene_bridge.cpp:2981, 2988`). There is no repaint-delay timer, vblank deadline predictor, or render-time budget anywhere in Seaside.
- `wlroots-0.20.2/backend/drm/drm.c:2082-2086` (`handle_page_flip`): Emits `present`, then **immediately** emits `output->events.frame` at vblank $T_0$ (the *beginning* of the new refresh interval).
- `wlroots-0.20.2/types/output/output.c:848-862` (`wlr_output_schedule_frame`): On an idle output, schedules `output->events.frame` on the next `wl_event_loop_add_idle` callback (sub-millisecond after the first damage or cursor move).
- `src/scene_bridge.cpp:2578-2580`: Calls `wlr_scene_output_send_frame_done(output->viewport, &now)` **immediately after `wlr_output_commit_state()` returns** — before the KMS page-flip completes.

#### Why Windows Feels Snappier (Even at Lower FPS)
Consider a 144 Hz monitor ($6.94\text{ ms}$ period) with a game running uncapped at **300 FPS** ($3.33\text{ ms}$/frame) without active async tearing (or with tearing latched off — see #4):
- **Seaside:** At vblank $T_0 = 0.0\text{ ms}$, `handle_page_flip` immediately triggers `output_frame()` → `commit_frame()`. Seaside immediately latches whatever game buffer was already finished *before* $T_0$ (age $\approx 1.5\text{ ms}$) and submits it to KMS for $T_1 = 6.94\text{ ms}$, locking `conn->pending_page_flip != NULL` (`output->frame_pending = true`) for the entire $6.94\text{ ms}$ interval. The **two fresher frames** the game completes at $t = 1.8\text{ ms}$ and $t = 5.1\text{ ms}$ cannot make $T_1$ and sit queued until $T_2$. Frame age at $T_1$ scanout start: **~8.4 ms**.
- **Windows DWM / Flip Model (and late-latching Linux compositors like Sway `max_render_time`, KWin, Mutter, Hyprland):** The compositor waits until $T_1 - \text{margin}$ (e.g., $t \approx 5.9\text{ ms}$), latches the brand-new frame completed at $t = 5.1\text{ ms}$, and flips it at $T_1 = 6.94\text{ ms}$. Frame age at $T_1$ scanout start: **~1.8 ms**.
- **Frame-paced clients (`wl_surface.frame`):** Because Seaside sends `frame_done` immediately at $T_0$ (for a frame that won't scan out until $T_1$), clients begin rendering Frame $N+1$ at $T_0$, finish at $T_0 + 2\text{ ms}$ while `frame_pending == true`, wait until $T_1$ to commit, and don't scan out until $T_2$ — **~1.5 to 2.0 full refresh intervals** of input-to-scanout delay.

#### Concrete Fix Plan
1. **Add per-output vblank-predicted repaint scheduling** in `scene_output` (`src/scene_bridge.cpp`):
   - Track `last_present_ns` and `refresh_ns` from `output->events.present` (`WLR_OUTPUT_PRESENT_HW_CLOCK`).
   - Maintain a rolling high-water estimate of compositor commit/render duration (`render_margin_ns`, e.g., initialized to `1.5 ms` for composed frames and `0.5 ms` for direct scanout, dynamically adjusted upward on missed vblanks and slowly decayed).
   - When `output->events.frame` fires on a fixed-refresh, non-tearing output, arm a `wl_event_source` timer (or `timerfd` with `TFD_TIMER_ABSTIME` for sub-millisecond accuracy — note libwayland's `wl_event_loop_add_timer` has 1 ms integer granularity, so a dedicated `timerfd` on `CLOCK_MONOTONIC` is strongly preferred for 144–360 Hz displays!) to wake at `next_vblank_ns - render_margin_ns`.
   - **Immediate bypass** (zero delay) when:
     - `tearing_candidate(output) != 0` and tearing is not rejected (async page flips should submit immediately), OR
     - `output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED` (VRR outputs should flip as soon as the frame is ready so scanout starts immediately without waiting for max-refresh period!).
   - Expose a `[render]` tuning knob (e.g., `max_render_time = "auto" | <ms>`) for power users.
2. **Align `wl_surface.frame` (`send_frame_done`) timing**:
   - Send `wlr_scene_output_send_frame_done` at the late-latched commit point (just before $T_1$) rather than right after $T_0$, or on `present` for clients paced to scanout completion, cutting ~1 full frame from client-side frame pacing.

---

### 2. Cursor Movement Forces Full Primary-Plane Commits (`WLR_OUTPUT_STATE_BUFFER`) & Steals VBlank Slots

**Scope:** Desktop cursor movement, unlocked games, and VRR stutter.
**Severity:** Critical (**explains why desktop mouse movement feels noticeably heavier than Windows**).

#### Verified Code Path
- `src/tty_drm.cpp:1193-1227` (`move_cursor`): Calls `wlr_output_cursor_move(target->cursor, local_x, local_y)` (`line 1212`).
- `wlroots-0.20.2/types/output/cursor.c:436-466` → `wlroots-0.20.2/backend/drm/drm.c:1199-1226` (`drm_connector_move_cursor`): Only writes `conn->cursor_x` and `conn->cursor_y` in memory (no immediate KMS cursor ioctl) and calls `wlr_output_update_needs_frame(output)`.
- `wlroots-0.20.2/types/scene/wlr_scene.c:1760-1764` (`scene_output_handle_needs_frame`): Calls `wlr_output_schedule_frame(output)`.
- `src/scene_bridge.cpp:2394, 2434, 2498` (`commit_frame`): Sees `wlr_scene_output_needs_frame == true` and runs the **full** `wlr_scene_output_build_state()` + `wlr_output_commit_state()` pipeline with `WLR_OUTPUT_STATE_BUFFER`.

#### Exact Failure Mechanism
1. **Desktop cursor lag (~1 full frame stale):** At $t = 0.5\text{ ms}$ after vblank $T_0$, the first mouse poll moves the cursor 1 px → triggers `idle_frame` → Seaside immediately submits a full `WLR_OUTPUT_STATE_BUFFER` commit and sets `output->frame_pending = true` until $T_1$. Every mouse poll for the next **93% of the refresh interval** ($t = 1.5\text{ ms} \dots 6.5\text{ ms}$ at 144 Hz, or $1.5 \dots 16\text{ ms}$ at 60 Hz) is frozen in software and cannot reach the display until $T_2$!
2. **Primary swapchain & GPU render pass waste:** Even when *nothing* on screen changed except the cursor position, `wlr_scene_output_build_state` acquires a primary swapchain buffer and runs a GLES2 render pass (with empty damage) just to move the hardware cursor plane.
3. **VBlank slot theft:** Moving the mouse right after vblank claims the output's single `pending_page_flip` slot, forcing an application or game frame arriving 1 ms later to wait an entire extra refresh cycle.
4. **VRR cursor spikes:** On VRR outputs, every 1000 Hz mouse move forces a primary-plane commit, snapping the monitor to max refresh and causing frame-time judder (partially addressed on unmerged `origin/perf/10-pointer-work` via `CursorPacing`, absent on `main`).

#### Concrete Fix Plan
1. **Immediate win (from Issue #1):** Late-latching repaint scheduling ensures cursor coordinates accumulated throughout the entire refresh period are latched right before $T_1$ instead of at $T_0 + 0.5\text{ ms}$ — slashing desktop cursor lag by **~60–85%**.
2. **Cursor-only DRM fast path (matching Windows WDDM / KWin):**
   - Patch vendored `wlroots 0.20.2` (`backend/drm/drm.c`, `backend/drm/atomic.c`) and `commit_frame()` (`src/scene_bridge.cpp`) to support **cursor-only commits** (no `WLR_OUTPUT_STATE_BUFFER`, no primary swapchain acquisition, no GLES2 render pass) when only `output->needs_frame` is set by cursor movement and `scene_output` has zero scene/buffer damage.
   - Where the kernel driver supports `DRM_MODE_ATOMIC_ASYNC_UPDATE` (or non-blocking cursor-plane async flip when no primary flip is pending), commit cursor position updates directly without consuming the primary page-flip slot.
   - Update `TtyDrm::on_output_commit` (`src/tty_drm.cpp:551`) so Seaside's hardware-cursor verification tracks cursor-only commits cleanly without requiring `WLR_OUTPUT_STATE_BUFFER`.
3. **VRR cursor coalescing:** Rebase and merge the `CursorPacing` mechanism from `origin/perf/10-pointer-work` (`72e9ff3`), so unlocked cursor movement during slow VRR frames does not force spurious primary flips.

---

### 3. No Compositor CPU Real-Time Priority (`SCHED_RR`) & Unverified GPU High-Priority Context (`CAP_SYS_NICE`)

**Scope:** All GPU-intensive and CPU-intensive games (especially when running uncapped at higher FPS).
**Severity:** Critical (**direct explanation of why higher FPS on Linux makes responsiveness *worse***).

#### Verified Code Path
- Zero calls to `sched_setscheduler`, `pthread_setschedparam`, `setpriority`, `rtkit` (`org.freedesktop.RealtimeKit1`), or `EGL_CONTEXT_PRIORITY_*` exist anywhere in `src/`.
- `src/tty_drm.cpp:817`: Calls `wlr_renderer_autocreate(drm->backend)`, which in `wlroots-0.20.2/render/wlr_renderer.c:234-266` prefers **GLES2** by default.
- `wlroots-0.20.2/render/egl.c:418-451`: Requests `EGL_CONTEXT_PRIORITY_HIGH_IMG`, **but silently falls back to `MEDIUM`** if denied (logging only `WLR_INFO`).
- `packaging/PKGBUILD`: Installs `/usr/bin/seaside` without `CAP_SYS_NICE` (`setcap cap_sys_nice=ep`).

#### Why Higher FPS Makes Responsiveness Worse
When a game runs uncapped at higher FPS on Arch Linux, it saturates GPU queues (99–100%) and spikes CPU load across game, DXVK/VKD3D, Wine, and shader-compiler threads:
- **On Windows:** `dwm.exe` runs at MMCSS high/real-time CPU priority and WDDM assigns it a dedicated **high-priority preemptive GPU hardware queue**.
- **On Seaside:**
  - Because `seaside` lacks `CAP_SYS_NICE`, Linux DRM drivers (`amdgpu`, `i915`, `xe`) **refuse `EGL_CONTEXT_PRIORITY_HIGH_IMG`** and silently drop Seaside's compositor context to **`MEDIUM` priority** — the exact same GPU queue priority as the game! Any compositing pass (desktop, borderless game, overlay, capture, cursor swapchain upload) gets stuck behind the game's 2–3 frame GPU queue.
  - Because Seaside's single-threaded event loop (which reads libinput, moves the cursor, delivers input to games, and submits KMS commits) runs at default `SCHED_OTHER` nice `0`, heavy game/shader threads preempt input and vblank handling, adding jitter right at the moment the GPU/CPU is busiest.

#### Concrete Fix Plan
1. **Grant `CAP_SYS_NICE` in packaging** (`packaging/PKGBUILD` via `.install` `setcap cap_sys_nice=ep /usr/bin/seaside`, plus Fedora/Ubuntu equivalents; or via systemd/PAM ambient capabilities), and drop unnecessary privileges immediately after acquiring RT scheduling and creating the high-priority EGL/Vulkan context.
2. **Acquire `SCHED_RR` for the compositor main event-loop thread** at startup (`src/session_entry.cpp`):
   - Try `sched_setscheduler(0, SCHED_RR, ...)` directly if `CAP_SYS_NICE` is present, with fallback to `rtkit` D-Bus `MakeThreadRealtimeWithPID` (`RLIMIT_RTTIME` set to e.g. `200 ms` so a bug can never hard-lock the machine; worker threads in `WorkQueue` explicitly reset to `SCHED_OTHER` via `SCHED_RESET_ON_FORK` / `pthread_setschedparam`).
3. **Verify and expose GPU context priority**:
   - Query `eglQueryContext(display, context, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &priority)` (or Vulkan queue priority) at renderer init and surface it in `seasidectl debug render` + startup logs (`high` vs `medium` fallback warning), so silent priority downgrade is immediately observable.

---

### 4. Fragile Tearing (`wp_tearing_control_v1`) Permanent Rejection Latch + Always-On Cursor Plane Conflict + Missing `wp_fifo_manager_v1`

**Scope:** Fullscreen games (Wayland & XWayland/Proton/DXVK/VKD3D).
**Severity:** High (**silently kills async tearing for an entire game session & degrades Vulkan FIFO pacing**).

#### Verified Code Path
- **Permanent tearing latch (`src/scene_bridge.cpp:2483-2542`):**
  - `commit_frame()` sets `state.tearing_page_flip = async` (`line 2497`) **without** testing first via `wlr_output_test_state()`.
  - If `wlr_output_commit_state(output, &state)` fails with `async == true` (`line 2537`), Seaside drops that frame, schedules a retry, and sets **`*tearing_rejected = true`** (`line 2541`).
  - `*tearing_rejected` is **never cleared** while `candidate == view->tearing_window` (`lines 2488-2491`) — meaning a **single transient kernel rejection disables async tearing for the entire rest of the game session** until the user leaves fullscreen or reconfigures the output!
- **Cursor-plane conflict with atomic async flip (`src/tty_drm.cpp:1081`, `wlroots-0.20.2/backend/drm/atomic.c:525-545`):**
  - Seaside forces the hardware cursor plane to stay active even when hidden/pointer-locked by staging a 16×16 `transparent_buffer` (`src/tty_drm.cpp:1081`).
  - `atomic_connector_add()` unconditionally adds cursor-plane properties (`fb_id`, `crtc_x/y/w/h`, `src_*`) to every atomic commit. On Linux DRM (`amdgpu` atomic async flip), any commit that mutates a non-primary plane (e.g., cursor hide/show on pointer lock, cursor move in unlocked/confined mode, or `fb_damage_clips` / first-flip modifier transitions) causes `drmModeAtomicCommit(..., DRM_MODE_PAGE_FLIP_ASYNC)` to return `-EINVAL` — immediately tripping Seaside's permanent `*tearing_rejected` latch!
- **Missing `wp_fifo_manager_v1` and `wp_commit_timing_manager_v1`:**
  - Absent on `main` (prototyped on unmerged `origin/perf/06-vulkan-fifo`). Modern Mesa Vulkan WSI (`vk_wsi_wayland`) relies on `wp_fifo_v1` for non-blocking FIFO pacing without frame-callback stalls or deep mailbox queues.
- **Global whitelist omission (`src/output_capture.cpp:600-621`):**
  - Isolated `workspace_client` apps do not receive `wp_linux_drm_syncobj_manager_v1` or `wp_tearing_control_manager_v1`.

#### Concrete Fix Plan
1. **Fix tearing failure handling (`src/scene_bridge.cpp:2483-2542`)**:
   - Do **not** permanently latch `*tearing_rejected = true` on a single failure. Immediately fall back synchronously on the same frame to a non-tearing commit (so no frame is dropped!), and only back off async tearing for N frames or after repeated consecutive failures on clean primary-only flips.
   - Skip `state.tearing_page_flip = true` on individual frames that also update cursor buffer/visibility/position or primary format/modifier, so transient plane updates do not poison tearing for subsequent frames.
   - Expose tearing attempt/success/fallback counters in `seasidectl debug render`.
2. **Rebase and merge `wp_fifo_manager_v1` + `wp_commit_timing_manager_v1`** from `origin/perf/06-vulkan-fifo`:
   - Resolve the documented 8 ms polling fallback for locked child subsurfaces (`Specification/Research/PERFORMANCE_PLAN.md` on that branch) by hooking child cached-state unlock notification directly in vendored `wlroots 0.20.2` instead of polling at 8 ms.
3. **Add `wp_linux_drm_syncobj_manager_v1` and `wp_tearing_control_manager_v1`** to `ordinary_app_globals` (`src/output_capture.cpp:600-621`) if GPU/game workloads run in isolated workspaces.

---

## Tier 2 — High-Impact Input & Per-Frame Hot-Path Overhead

### 5. Per-Game-Frame Input-Loop Thrashing: 4× Hit-Tests + 2× Spurious `wl_pointer.frame` on Every Fullscreen Commit + 8 kHz Empty Frame Spam

**Scope:** All fullscreen games (especially 200–500+ FPS & 1000–8000 Hz mice).
**Severity:** High.

#### Verified Code Path
1. **Every fullscreen buffer commit (`src/desktop.cpp:741-743`):**
   ```cpp
   } else if (input_ && (current.fullscreen || was_fitting)) {
       input_->refresh_pointer();
   }
   ```
   Because `current.fullscreen` is `true` on **every** `wl_surface.commit` of a fullscreen game, `Desktop::window_event()` calls `input_->refresh_pointer()` at game FPS (200–500+ Hz).
2. **Duplicate constraint commit hook (`src/tty_input.cpp:442-447`):**
   `handle_constraint_commit()` is attached to `constraint->surface->events.commit` and **also** calls `refresh_pointer_focus()` on the exact same commit.
3. **Duplicate scene hit-testing inside `refresh_pointer_focus()` (`src/tty_input.cpp:839-885`, `396`):**
   `update_pointer_target()` runs `seaside_scene_window_at()` (hit-test #1), emits `wl_pointer.motion` (when unlocked), then calls `refresh_constraint()` which calls `pointer_target()` → `seaside_scene_window_at()` **again** (hit-test #2), followed by `wlr_seat_pointer_notify_frame()` (`line 879`).
   - **Net cost per fullscreen game frame:** **4× scene hit-tests + 2× spurious `wl_pointer.frame`** (and `wl_pointer.motion` if unlocked) pushed over the Wayland socket to the game (and through `xwayland-satellite` → Xwayland → Wine) at 200–500+ Hz!
4. **Duplicate hit-testing on raw mouse polls (`src/tty_input.cpp:1034, 1014, 852, 396`):**
   - Unlocked motion with any constraint object alive in the session: **2× `seaside_scene_window_at` per poll** (16,000/s at 8 kHz).
   - Confined pointer (`WLR_POINTER_CONSTRAINT_V1_CONFINED`): **up to 4× `seaside_scene_window_at` per poll** (32,000/s at 8 kHz).
5. **Empty `wl_pointer.frame` spam while locked (`src/tty_input.cpp:1246`):**
   `handle_pointer_frame()` unconditionally sends `wlr_seat_pointer_notify_frame(input->seat)` on every motion event even when `pointer_locked(input)` suppressed all `wl_pointer.*` events — doubling Wayland protocol traffic at 1000–8000 Hz.

#### Concrete Fix Plan
1. Gate `Desktop::window_event()`'s `input_->refresh_pointer()` (`src/desktop.cpp:741-743`) so it only fires when window projection/geometry/scale/input-region actually changed (not on pixel-only buffer commits).
2. In `handle_constraint_commit()` (`src/tty_input.cpp:442-447`), only refresh when the constraint's region, active state, or surface input region changed (or deduplicate per commit).
3. Pass the already-computed `TtyPointerTarget` from `update_pointer_target()` directly into `refresh_constraint()` (merging and extending `origin/perf/10-pointer-work` commit `3e4b6b0`, and reusing `origin` in `move_pointer()` for confined pointers) so every motion event does at most **1** hit-test.
4. Track whether any `wl_pointer` event (`enter`/`leave`/`motion`/`button`/`axis`) was queued since the last frame, and skip `wlr_seat_pointer_notify_frame()` in `handle_pointer_frame()` when nothing was emitted (e.g., locked pointer relative motion).
5. Incorporate `origin/perf/10-pointer-work` commit `68cb807` (`activity_needs_scan_` fast path in `IdlePower::activity()`).

---

### 6. Synchronous GPU→CPU Readback on Client Cursor Surface Updates

**Scope:** Desktop apps (browsers, Electron, editors) and games with custom/animated cursors.
**Severity:** High (**main-loop GPU-drain hitches on cursor changes**).

#### Verified Code Path
- `src/tty_drm.cpp:1708-1728` (`TtyDrm::set_cursor_surface`) → `src/tty_drm.cpp:201-264` (`copy_cursor_surface`):
  - Runs on every client cursor surface commit — including metadata-only commits (hotspot updates or frame-callback requests).
  - Calls synchronous **`wlr_texture_read_pixels()`** (`line 230`), forcing the main compositor thread to stall until the GPU drains, then runs a CPU transform/swizzle loop (`lines 248-262`), optional CPU scaling (`scale_cursor_buffer`, `lines 1019-1050` when `scale != 1.0`), and then `wlr_output_cursor_set_buffer()` re-uploads and GPU-blits the buffer into `output->cursor_swapchain`!
  - If the cursor surface carries an explicit-sync acquire timeline that isn't signaled yet (`lines 210-219`), `copy_cursor_surface()` immediately returns `nullptr` and flashes the built-in 16×16 default arrow.

#### Concrete Fix Plan
1. **Immediate win:** Merge `origin/perf/10-pointer-work` commits `fde902b` (cache/reuse cursor pixels on metadata-only commits) and `d35eb07`/`45bf113` (async `wlr_drm_syncobj_timeline_waiter` instead of dropping to the default arrow).
2. **Eliminate GPU→CPU readback entirely:** Render/blit GPU-backed client cursor textures directly into a GPU cursor buffer (or pass the surface's `wlr_buffer` / GPU-scaled buffer directly to `wlr_output_cursor_set_buffer`, applying transform/scale in the GPU pass), restricting `wlr_texture_read_pixels()` to SHM/Pixman-only paths.

---

### 7. Synchronous Full-Desktop Re-Projection Before Delivering Mouse Clicks

**Scope:** All desktop clicks and unlocked game clicks (menus, inventories, RTS/MOBA/ARPG).
**Severity:** Medium–High (**adds synchronous layout + scene + IPC latency before every click reaches the app**).

#### Verified Code Path
- `src/tty_input.cpp:1168-1192` (`handle_pointer_button`): On every first mouse button press (`button_count == 0`) with `!input->constraint`, calls `input->observer->pointer_button(...)` → `Desktop::button()` **before** `wlr_seat_pointer_notify_button()` (`line 1192`).
- `src/desktop.cpp:1114-1159`: `Desktop::button()` calls `windows_.click(id)` and **unconditionally** calls `project_focus(previous)` (`line 1156`) — even when `id == previous` (clicking the already-focused window!).
- `src/desktop.cpp:265-274`: Because `windows_.ordinary_focus_pair(*previous)` only applies to settled floating window pairs, clicking an already-focused tiled or fullscreen window falls into a **full `Desktop::project()`** (`line 272`): querying layer work areas, calling `scene_.place_window()` on every window, refreshing pointer focus (extra hit-test + `wl_pointer.frame`), and running `outputs_.sync_fullscreen()`, `outputs_.refresh()`, and `control_.publish(*ipc_)` synchronously before the button press is sent!

#### Concrete Fix Plan
1. In `Desktop::button()` (`src/desktop.cpp:1114-1160`), detect no-op clicks: if `id == previous && id == keyboard_window_`, no layer had focus, no stacking/fullscreen demotion occurred, and no drag started, **skip `project_focus()` completely**.
2. Even when focus does change, avoid calling `outputs_.sync_fullscreen()` / `outputs_.refresh()` / full-window `place_window()` loops unless fullscreen state or window geometry actually changed.

---

### 8. XWayland Triple-IPC Hop (`seaside-xwayland-satellite`), 1 ms Quantized Relative-Pointer Timestamps, and Missing Pointer Warp

**Scope:** Steam / Proton / Wine X11 games and 2000–8000 Hz gaming mice.
**Severity:** Medium–High.

#### Verified Code Path
- **Triple-IPC hop (`src/satellite.cpp:274-423`):** Seaside does not use wlroots' embedded `wlr_xwayland` (zero references in `src/` despite `xwayland=enabled` in `meson.build:51`); it launches an out-of-process `seaside-xwayland-satellite` proxy. Every mouse event (at 1–8 kHz) and every game buffer commit (at 200–500 FPS) traverses:
  `Seaside ↔ Wayland socket ↔ seaside-xwayland-satellite ↔ Wayland socket ↔ Xwayland ↔ X11 socket ↔ Proton/Game`
  with neither `seaside-xwayland-satellite` nor `Xwayland` running at elevated priority.
- **1 ms timestamp quantization (`src/tty_input.cpp:1061`, `wlroots-0.20.2/backend/libinput/pointer.c:32`):**
  `wlr_relative_pointer_manager_v1_send_relative_motion` receives `(uint64_t)event->time_msec * 1000` because `wlr_pointer_motion_event` truncates libinput's microsecond timestamp (`libinput_event_pointer_get_time_usec`) to `uint32_t time_msec`. At 2000–8000 Hz (0.125–0.5 ms intervals), consecutive mouse packets carry identical or 1 ms-jittered timestamps, degrading engines that compute pointer velocity or input smoothing from `utime`.
- **Missing pointer warp & unlock hint (`src/tty_input.cpp:156-171`):**
  Seaside implements neither `wp_pointer_warp_v1` nor `zwp_locked_pointer_v1.set_cursor_position_hint` in `leave_constraint()`, causing cursor jumps when unlocking in menus or breaking unlocked `XWarpPointer` in X11/Wine games.

#### Concrete Fix Plan
1. **Preserve microsecond timestamps in vendored `wlroots 0.20.2`:** Add `uint64_t time_usec` from `libinput_event_pointer_get_time_usec()` to `wlr_pointer_motion_event` and pass `event->time_usec` directly to `wlr_relative_pointer_manager_v1_send_relative_motion()` (`src/tty_input.cpp:1061`).
2. **Implement `wp_pointer_warp_v1` and `cursor_position_hint`** in `TtyInput` (`src/tty_input.cpp:156-171`).
3. **Prioritize XWayland path / reduce hops:** Give `seaside-xwayland-satellite` (and its child `Xwayland`) elevated scheduling priority when launched (or evaluate direct `wlr_xwayland` integration longer-term to remove an entire process hop). For games that support it, document testing native Wayland (`PROTON_ENABLE_WAYLAND=1` / `SDL_VIDEODRIVER=wayland`) to bypass XWayland entirely.

---

### 9. Full Scene-Graph Walk on Every `wp_viewport` Commit, Unthrottled Move Drags & Always-On Global `wl_protocol_logger`

**Scope:** Fractional-scaled apps, viewported games/XWayland, window dragging, and high-frequency Wayland traffic.
**Severity:** Medium.

#### Verified Code Path
- **`damage_native_viewport()` (`src/scene_bridge.cpp:383, 1044-1067`):** On every `wl_surface.commit` of any surface with `wp_viewport` and non-empty `buffer_damage`, executes `wlr_scene_node_for_each_buffer(&scene->tree.node, ...)` — walking **every buffer node in the entire compositor** at 200–500 Hz just to find the matching `wlr_scene_buffer`.
- **Unthrottled window move drags (`src/desktop.cpp:1194-1206`):** Resize drags are frame-paced via `before_output_frame`, but move drags run `apply_drag_motion()` → `project_window()` → `seaside_scene_place_window()` (including blur teardown/rebuild + IPC publish) on **every raw mouse poll** (1000–8000 Hz).
- **Global `wl_protocol_logger` (`src/tty_input.cpp:482-510, 1695`):** `track_constraint_region()` runs on every Wayland request and event across all clients solely to work around wlroots 0.20's inability to distinguish null vs explicitly empty constraint regions.

#### Concrete Fix Plan
1. Replace the scene-wide walk in `damage_native_viewport()` with an $O(1)$ lookup (store the associated `wlr_scene_buffer *` / `wlr_scene_surface *` via a `wlr_addon` on `wlr_surface` or inside `blur_surface`).
2. Frame-pace move drags in `Desktop::motion()` (`src/desktop.cpp:1194-1206`) identically to resize drags.
3. Replace the global `wl_protocol_logger` with a ~5-line patch in vendored `wlroots 0.20.2` (`types/wlr_pointer_constraints_v1.c`) that exposes whether a constraint region was explicitly set empty.

---

## Tier 3 — Conditional Stalls & Direct Scanout Breakers

### 10. Backdrop Blur Synchronous GPU Pipeline Drain & Cross-Monitor Frame Storms (`render.blur.enabled = true`)

**Scope:** Only when `[render.blur] enabled = true` (off by default), but **catastrophic** when enabled — including on dual-monitor setups where a blurred app sits on Monitor 2 while gaming on Monitor 1.
**Severity:** Critical when enabled.

#### Verified Code Path
- **Synchronous GPU drain (`src/scene_blur_gles.cpp:224-233`, `src/scene_blur.cpp:486-578`):**
  - Even on the GLES 3.1 compute path, `seaside_blur_filter_gles()` calls **`glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, bytes, GL_MAP_READ_BIT)`** + `memcpy()` synchronously inside `commit_frame()`, stalling the main compositor thread until the GPU finishes all queued work (tens of milliseconds under 100% GPU game load!).
  - Below `16384` pixel-passes or on Vulkan/Pixman, `read_backdrop()` calls synchronous **`wlr_texture_read_pixels()`** + CPU box blur (`filter_image()`).
  - Allocates a fresh GBM buffer via `wlr_allocator_create_buffer()` (`src/scene_blur.cpp:521`) on every backdrop change, then re-uploads CPU pixels back to the GPU via `update_patch()` (`line 723`).
- **Cross-monitor frame storm (`src/scene_bridge.cpp:361-385`):** `invalidate_blur()` fires on **every `wl_surface.commit`** across the entire compositor and wakes **every** output with `blur_active == true` — so a 300 FPS game on Monitor 1 triggers 300 Hz blur wakeups on Monitor 2!
- **Per-frame occluder walk (`src/scene_bridge.cpp:2224-2253`):** `prepare_blur()` still runs `collect_coverage()` + `collect_occluders()` every frame on non-fullscreen windows hidden behind a fullscreen game.
- **Disables scanout & tearing (`src/scene_bridge.cpp:2417-2420, 2487`):** Locks `attach_render` and forces `async = false` whenever blur is active on an output (e.g., borderless game or translucent `always_on_top` overlay).

#### Concrete Fix Plan
1. Keep blurred backdrop output **entirely on GPU** (persistent per-patch swapchain/FBO texture bound directly to `wlr_scene_buffer` — zero `glMapBufferRange`, zero `wlr_texture_read_pixels`, zero per-change `wlr_allocator_create_buffer`, zero CPU-to-GPU re-upload).
2. Scope `invalidate_blur()` strictly to outputs intersecting the committing surface's geometry/workspace.
3. Early-out `prepare_blur()` on outputs covered by an opaque fullscreen window when no `always_on_top` window sits above it.

---

### 11. Direct Scanout Silent Breakers, Screen Capture Overhead & Blocking VRR / Syncobj Fallbacks

**Scope:** Fractional scaling, OBS/Discord/PipeWire/`grim` capture, VRR transitions, and explicit-sync error paths.
**Severity:** Medium–High when triggered.

#### Verified Code Path
1. **Fractional scaling + `fullscreen_background` breaks direct scanout (`src/scene_bridge.cpp:3273-3289`, `wlroots-0.20.2/types/scene/wlr_scene.c:1941-1942`):**
   `view->fullscreen_background` is unconditionally enabled while fullscreen. Under fractional output scaling (`floor(scale) != scale`), wlroots disables its black-rect omission optimization when `render_list->size != 0`. Any letterboxed or non-opaque (`ARGB8888` without full opaque region) fullscreen game ends up with `list_len == 2` and silently falls back to composition.
2. **Active monitor capture kills direct scanout AND tearing (`src/output_capture.cpp:130-170, 224-275, 433-450`, `src/scene_bridge.cpp:2148`, `src/legacy_capture.cpp:341-367`):**
   - `update_render_lock()` calls `wlr_output_lock_attach_render(output, true)` while any `ext-image-copy-capture` output session or `zwlr-screencopy` frame is active (plus 250 ms cooldown), which disables **both direct scanout and async tearing**.
   - `get_pointer_cursor = nullptr` (`output_capture.cpp:95`, `window_capture.cpp:530`), forcing an extra full-resolution GPU cursor-composite pass and causing `OutputCapture::cursor_changed()` to call `wlr_output_schedule_frame()` on **every mouse movement**.
   - Legacy `zwlr_screencopy` is SHM-only and executes synchronous `wlr_texture_read_pixels()` on the main loop (`origin/perf/05-capture-dmabuf` unmerged).
3. **Blocking atomic commits on VRR fullscreen toggle (`src/output_config.cpp:410-440`, `src/tty_drm.cpp:1310-1337`):**
   `configure_output()` commits `WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED` without `WLR_OUTPUT_STATE_BUFFER`, causing wlroots (`backend/drm/drm.c:955-956`) to submit a **blocking** `drmModeAtomicCommit`. Also `adaptive_sync` defaults to `"off"` (`src/config.hpp:132`).
4. **Synchronous explicit-sync fallback stalls (`src/scene_bridge.cpp:2284, 2338, 2351`):**
   `glFinish()` in `mark_sampled()` / `finish_failed_gles_pass()` and blocking `drmSyncobjTimelineWait(..., INT64_MAX)` in `wait_for_render()`.
5. **Missing gaming/display protocols:**
   - `wp_content_type_manager_v1` (no `game` content-type / HDMI-DP ALLM signaling; TVs and some gaming monitors stay out of low-latency Game Mode).
   - `zwp_keyboard_shortcuts_inhibit_manager_v1` (fullscreen games cannot inhibit compositor hotkeys).
   - `select_drm_mode()` (`src/tty_drm.cpp:1279-1308`) picks the highest refresh rate at the EDID preferred resolution, but on dual-mode monitors (e.g., 4K@60 preferred + 1080p@240 alternate), `"auto"` will pick 60 Hz unless overridden in `config.toml`.

#### Concrete Fix Plan
1. Disable `view->fullscreen_background` when the fullscreen buffer fully covers the output and is opaque, preserving direct scanout under fractional scaling.
2. Implement `get_pointer_cursor` in `output_capture.cpp` and `window_capture.cpp` (eliminating extra GPU cursor passes and mouse-driven frame scheduling during OBS/Discord capture), and rebase/merge DMA-BUF screencopy from `origin/perf/05-capture-dmabuf` (note: keep SHM fallback for Vulkan until wlroots exposes verified release fences).
3. Apply `adaptive_sync` toggles piggybacked on the next `WLR_OUTPUT_STATE_BUFFER` commit in `commit_frame()` instead of a standalone blocking atomic commit.
4. Add `wp_content_type_manager_v1` (propagating `DRM_MODE_CONTENT_TYPE_GAME` via vendored wlroots) and `zwp_keyboard_shortcuts_inhibit_manager_v1`.

---

## Tier 4 — Linux / Arch Runtime Interactions (Outside Seaside's Code, Amplifying the Gap vs Windows)

Even after fixing Seaside, three OS/driver differences explain why higher FPS on Arch Linux can still feel less responsive than Windows if unaddressed:

1. **GPU-Bound Render Queue Depth (The Classic "Higher FPS = Higher Lag" Paradox):**
   - On Windows, DXGI Flip Model + **NVIDIA Reflex / AMD Anti-Lag / Ultra Low Latency Mode** restricts the GPU render queue to 1 frame.
   - On Arch Linux (Mesa RADV/ANV or NVIDIA + DXVK/VKD3D-Proton), an uncapped game running at 99–100% GPU utilization frequently builds a **2–3 frame GPU command queue**. Throughput (FPS) increases slightly while input-to-photon latency jumps by **15–30 ms**.
   - **Mitigation:** Pair Seaside's tearing / VRR / `wp_fifo_v1` support with `DXVK_MAX_FRAME_LATENCY=1`, in-game Reflex/Anti-Lag where supported, or a frame-rate cap ~3–5% below GPU saturation (or ~3 FPS below monitor max Hz with VRR enabled).
2. **Untested Bare-Metal Hardware Qualification:**
   - As documented in `Specification/PUBLIC_DOCUMENTATION.md`, Seaside `v1.4.0` has only been live-tested in Arch VirtualBox (`vmwgfx` + Pixman, 60 Hz). Real AMD/Intel/NVIDIA GLES2 vs `WLR_RENDERER=vulkan` behavior, direct scanout hit rate, active tearing acceptance, and `EGL_CONTEXT_PRIORITY_HIGH_IMG` status have not yet been verified on physical hardware.
3. **Default Config Settings on Arch (`~/.config/seaside/config.toml`):**
   - `adaptive_sync` defaults to `"off"` (enable `"fullscreen"` on VRR displays).
   - `input.mouse.profile` is fixed to `"flat"` (`sensitivity = 0.0`), which matches Windows with "Enhance pointer precision" disabled; however, devices not advertising `LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT` skip `configure_pointer()` (`src/tty_input.cpp:1466-1472`) and never get `sensitivity` applied.

---

## Immediate On-Hardware Verification Checklist (Run Before & After Fixes)

Run these on your Arch machine under Seaside to pinpoint which specific bottlenecks are firing on your hardware right now:

1. **Inspect live presentation mode, tearing rejection, VRR, and scanout status while a game is running:**
   ```sh
   seasidectl debug render
   ```
   Check whether the gaming monitor actually reports `scanout` vs `composed`, whether `tearing_reason` says `"backend rejected asynchronous presentation"` (proving Issue #4 latched off!), and whether `adaptive_sync` / refresh rate match your monitor.
2. **Check whether wlroots silently lost high-priority GPU context (Issue #3):**
   Inspect Seaside's stderr log for:
   `Failed to obtain a high priority context`
3. **Measure frame commit vs present timestamps:**
   ```sh
   seasidectl trace start
   # move mouse / play game for 5 seconds
   seasidectl trace stop
   seasidectl trace export /tmp/seaside-trace.json
   ```
   Compare `commit` timestamps against `present` timestamps: you should see commits occurring immediately after the previous `present` (Issue #1) and full buffer commits firing on pure mouse movement (Issue #2).
4. **Compare XWayland (`seaside-xwayland-satellite`) vs native Wayland (Issue #8):**
   Test a Proton game with `PROTON_ENABLE_WAYLAND=1` (or an SDL2/3 game with `SDL_VIDEODRIVER=wayland`) vs default XWayland to isolate the triple-IPC hop.
5. **Confirm `[render.blur] enabled = false`** and test with OBS/Discord capture closed to separate Tier 3 stalls from Tier 1/2 baseline latency.

---

## Prioritized Remediation Roadmap

### Phase 1 — Highest Impact / Lowest Risk (Immediate Feel Transformation)
1. **CPU RT priority + `CAP_SYS_NICE` + GPU context priority check** (Issue #3) — stops high-FPS games from starving Seaside's input and compositing queues.
2. **Stop per-frame input thrashing & click stalls** (Issues #5, #7, #9):
   - Gate `Desktop::window_event` `refresh_pointer()` on actual geometry/projection change.
   - Deduplicate `handle_constraint_commit` + merge `origin/perf/10-pointer-work` hit-test reuse (`3e4b6b0`) & `IdlePower` fast path (`68cb807`).
   - Suppress empty `wl_pointer.frame` while pointer-locked.
   - Short-circuit `Desktop::button` no-op clicks before button delivery.
   - Make `damage_native_viewport()` $O(1)$ and frame-pace window move drags.
3. **Fix client cursor GPU→CPU stalls** (Issue #6) — merge `origin/perf/10-pointer-work` pixel caching (`fde902b`) + syncobj waiter (`d35eb07`/`45bf113`), then move cursor upload to GPU-only blit.
4. **Fix tearing permanent-rejection latch** (Issue #4) — fallback without dropping frames and without poisoning the whole game session on transient cursor/plane conflicts.

### Phase 2 — Core Display & Cursor Architecture (Closes the Remaining Gap With Windows DWM/WDDM)
5. **VBlank-predicted late-latching repaint scheduler (`timerfd`) + aligned `frame_done`** (Issue #1) — slashes ~0.8–1.5 full refresh cycles off desktop cursor and non-tearing game latency (with instant bypass for VRR & async tearing).
6. **Cursor-only DRM commits + VRR cursor pacing** (Issue #2) — stop cursor moves from forcing `WLR_OUTPUT_STATE_BUFFER` primary commits and stealing vblank slots; merge `CursorPacing` (`72e9ff3`) for VRR.
7. **Rebase & land `wp_fifo_manager_v1` + `wp_commit_timing_manager_v1`** (Issue #4 / `origin/perf/06-vulkan-fifo`) — replace the 8 ms child-lock polling fallback with a vendored-wlroots notification hook.

### Phase 3 — Gaming Polish & Conditional Stall Elimination
8. **Microsecond relative-pointer timestamps (`time_usec`) + `wp_pointer_warp_v1` + `cursor_position_hint` + `wp_content_type_manager_v1` + `zwp_keyboard_shortcuts_inhibit_manager_v1`** (Issues #8, #11).
9. **Remove global `wl_protocol_logger` via 5-line vendored-wlroots patch** (Issue #9).
10. **GPU-resident backdrop blur + output-scoped `invalidate_blur()`** (Issue #10).
11. **Fractional-scale `fullscreen_background` scanout fix, non-blocking VRR commits, capture `get_pointer_cursor` + `origin/perf/05-capture-dmabuf` rebase** (Issue #11).
12. **Evaluate direct `wlr_xwayland` (or prioritized `seaside-xwayland-satellite`)** for X11 Proton/Wine titles (Issue #8).
