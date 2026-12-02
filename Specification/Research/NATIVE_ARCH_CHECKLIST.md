# Native Arch desktop checklist

Use this checklist to qualify Seaside on native Arch with AMD graphics. Start
with first login, then exercise the relevant apps, physical devices, and
workloads. Record results in a test report using the details below.
[Part 7 handoff](../Parts/Part-07/HANDOFF.md) · [Part 8 handoff](../Parts/Part-08/HANDOFF.md) · [Part 9 handoff](../Parts/Part-09/HANDOFF.md) · [Performance investigations](PERFORMANCE.md)

## Evidence going into the native run

On 2026-11-22 the Arch VirtualBox guest at `d198f789a2a2` passed 50
suite checks and all 301 GoogleTest cases. The standalone DRM probe also
passed on `vmwgfx`. With Pixman, the terminal shell kept its PID across a
VT switch and accepted input after returning. Earlier trials with the same
compositor code verified display sleep and wake, startup with the only virtual
connector disabled, and client, focus and cursor recovery on reconnect.
A disposable guest did not return from its RTC suspend request. System resume
and the AMD display checks below remain open on physical hardware. [Hardening review](HARDENING_REVIEW.md#implementation-and-verification)

## First login

- [ ] Install the candidate package on the native Arch system. Record the
  exact revision and SHA-256 checksum. Use `pacman -Q seaside` and
  `pacman -Qoq /usr/bin/seaside` to verify the installed version and owner.
  Run the first-login checks from that package. [Install on Arch](../USER_GUIDE.md#install-on-arch)
- [ ] Start Seaside from the logged-in TTY. Open `foot`, use the keyboard and
  pointer, and exit back to the same TTY. Check the hardware cursor on every
  enabled output and verify the expected resolution, refresh rate, and scale.
- [ ] Switch away from the active VT and back with applications open. Check
  input, focus, display layout, and cursor recovery. Repeat after suspend and
  resume once that path is ready.

## Window handling and configuration

- [ ] In both Dwindle and scrolling layouts, open a tile beside a slow-redrawing
  test window and immediately reselect the current workspace. Watch
  `seasidectl events` and query `seasidectl focus` from a separate shell.
  Check that a typed key and the close shortcut reach the window visibly
  focused at the time of each action. Repeat with openings on two outputs,
  alternating which newcomer supplies its configured size first. Each ready
  tile should appear with the neighbor's current buffer fitted to its new
  bounds, even while the other output still shows its previous layout. Check
  pointer coordinates before and after the neighbor redraws. A wrong-size
  newcomer may retain the previous layout until it redraws or its workspace's
  90 ms deadline expires. Stagger two stalled openings. After the first
  timeout, type on the still-held output: the visible old client should get
  the key. Rotating the other output without changing this workspace's
  bounds, primary assignment or tiled layout should leave its opening pending.
- [ ] Resize a floating window with a child dialog. Drag to its size limit
  and reverse direction. Verify the window responds as soon as the requested
  size moves back within bounds, the dialog stays aligned and clickable, and
  keyboard focus is preserved. Record window count, refresh rate and any
  missed frames when comparing small and busy desktops. [Host CPU measurements](HARDENING_PERFORMANCE.md)
- [ ] In a test profile on the usual config filesystem, change `gaps_inner`
  with the editor normally used and switch an intermediate profile symlink.
  A half-written save must leave the active settings intact. After the save
  completes, check the visible gaps and `seasidectl status`. Record the editor,
  filesystem and any additional save needed for a managed file. [Config recovery](../USER_GUIDE.md#configure-seaside)
- [ ] Start with a fresh test state directory. Run `seasidectl trace start`,
  resize a window, then run `seasidectl trace stop` and `seasidectl trace export`.
  Verify the returned file contains frame records, has mode `0600`, and its
  enclosing `traces` directory has mode `0700`.

## Part 7 checks still open

An Arch VM verified the underlying sharing and playback paths. The checks
below use the actual apps, receiving clients, and physical devices on native
Arch. [Part 7 VM evidence](../Parts/Part-07/HANDOFF.md#arch-vm-verification-from-2026-11-21)

### OBS and Discord sharing

Run the sharing checks for both apps and record the outcome separately for
each. Check OBS in the preview and a local recording. Check Discord from the
receiving end of a test call.

- [ ] Share a whole monitor. Verify the chosen output, cursor behavior, and
  live motion. Cancel the chooser, then start and stop sharing again.
- [ ] Share a native Wayland window and a satellite-backed X11 window. Move
  and resize each target, overlap it with another application, and switch to
  another workspace while the target keeps changing. Verify the receiver
  still sees the original window, overlapping content stays out of the
  stream, and capture leaves focus where the user put it.
- [ ] Close the shared window and confirm the stream ends. Start a new share
  and verify that the chooser can select a different source.
- [ ] Share a monitor with desktop sound enabled. Play two distinguishable
  sounds on the intended playback device and confirm both reach the receiver.
  Check audio/video sync, mute, and changing the playback device mid-share.
  Record which devices the app actually includes in the mix.

### Physical audio and keys

- [ ] Check normal playback through the speakers, headphones, and any other
  audio devices normally used. Switch the default output while audio plays.
- [ ] Test microphone input in OBS and a Discord call. Check the intended
  input, mute, and switching microphones where applicable. Verify desktop
  share audio and microphone audio can be controlled independently.
- [ ] Press the physical volume-up, volume-down, and mute keys. Try the
  keyboard's Fn and Fn Lock combinations where available. Verify five-point
  changes on the current default output, the 100% cap, and mute toggle.
  Check that ordinary F10–F12 reach a focused app when they emit function-key
  events, and try any media-key remapping used on the main desktop.

## Part 8 native display checks

Start Seaside from a logged-in native Arch TTY with the AMD renderer.
Use the read-only collector inside the running session to record the display
and presentation state around each trial. Give each run a short label, such as
`fullscreen before sharing` or `after VT return`.

```sh
python3 tests/hardware/part8_display.py 'fullscreen before sharing' --seconds 5
```

- [ ] Check active hardware cursor planes and cursor alignment on each AMD
  output at 1.0, 1.25 and 1.5 scale and at the supported rotations. Repeat after
  a mode change, VT switch, suspend/resume, and reconnect. Move the pointer
  across monitor boundaries and check that it reaches the expected pixels.
- [ ] Check the black arrow's white outline on dark and light content and
  verify that its tip matches the click point. Move between the desktop,
  text fields, links, and resize handles. Check that the requested shape
  and hotspot track focus, output transitions, pointer lock, and capture.
- [ ] Use two physical monitors with different refresh rates and, where
  available, two similar displays with ambiguous EDIDs. Reconnect on another
  port, unplug the primary and secondary in turn, and reconnect after removing
  every output. Verify primary ranking and stability, workspace migration and
  restoration, preservation of manual workspace moves, and client survival.
- [ ] Use a native DMA-BUF client with `linux-drm-syncobj`. Observe acquire and
  release fences through composition, direct scanout and selected-window
  capture, including a hidden window. Exercise replacement or destruction of
  a buffer, client or output with a fence pending. Include removing the
  surface's sync object before committing a replacement buffer. Check
  implicit-sync clients on the same GPU and look for corruption or stuck
  buffers.
- [ ] Compare an eligible fullscreen or ordinary surface with composition for
  overlap, scaling, rotation, the config-error banner, and active capture.
  Verify actual AMD scanout and recovery after each obstacle is removed. Record
  presentation feedback, KMS state, fallback reasons, idle work, frame pacing
  and missed presentations with matched workloads. Use external equipment for
  physical input-to-photon timing if it is measured.
- [ ] **Rotated hardware zero-copy:** use a v6 client that presents an
  asymmetric DMA-BUF in the hinted orientation; correlate presentation
  `zero_copy` with the actual KMS primary plane and displayed orientation.
  `part8-scanout-transform` verifies protocol events, pixels and wlroots'
  scene path with SHM. `seaside-part4-fixture scanout-transform-render-node
  /dev/dri/renderD128` also exercises composition DMA-BUF feedback using GLES2
  and headless outputs; neither test observes a KMS plane.
- [ ] Run fullscreen Steam/Proton and native clients on a VRR-capable monitor.
  Verify fixed refresh with VRR off, per-output fullscreen VRR, and `always`
  where supported. Use a client that sets an async hint to verify supported
  fullscreen-only tearing and synchronized fallback for a rejected flip.
  Check preserve/stretch, focus, pointer lock and shortcuts during game play.
- [ ] Enable night light at 4500 K, check the hardware LUT and visible warmth,
  adjust the temperature, and turn it off. Verify color restoration through
  a VT switch, modeset and resume, and on mixed-capability outputs. Observe
  direct scanout with and without the LUT. An unsupported monitor should stay
  available with its prior colors. If a commit is rejected during a transition,
  compare the visible result with `seasidectl night-light status` and record
  whether the requested state recovers when synchronized composition resumes.

## Part 9 native display checks

- [ ] With multiple physical monitors attached, let an unfocused monitor sleep
  while a visible fullscreen client keeps its own monitor awake. Repeat with
  an idle-inhibiting Wayland client. Move it between outputs and hide, unmap,
  or close it, then check that the affected idle timer resumes. Wake each
  monitor separately with its relevant keyboard or pointer input.
- [ ] On AMD, verify visible display sleep, input wake, the restored mode and
  hardware cursor, and continuity of focus and workspace assignment. Include
  different refresh rates and scales, an active share when sleep is requested,
  and live idle or display configuration edits while a monitor sleeps. If the
  driver rejects a sleep request, give the monitor fresh input, leave it idle
  for another configured interval, and record whether it sleeps and wakes.
- [ ] Suspend and resume with several clients open. Repeat with one display
  asleep, across a VT switch, and after a connector or input device changes.
  Check display power, cursor readback, pointer and keyboard focus, workspaces,
  layer reservations and active capture behavior. Try a fresh share after
  resume when the session services return.
- [ ] Use the intended external panel or launcher on the actual multi-monitor
  layout. Check work-area changes, keyboard and pointer focus, and panel
  visibility on each monitor when a game enters and exits fullscreen.

## Main desktop use

- [ ] Use the usual browser, chat, terminal, and X11 apps across workspaces.
  Try everyday clipboard and primary selection transfers and drag-and-drop.
- [ ] Plug and unplug the monitors and input devices normally used. Check
  workspace placement, focus, hardware cursor, and recovery when a display
  returns. Try the usual mixed refresh rates, scaling, and rotations.
- [ ] Run representative fullscreen games, including the usual Steam/Proton
  titles. Check first launch, relative pointer and pointer lock, focus on
  return, and fullscreen presentation with the normal monitor settings.
- [ ] Verify native direct scanout and composition transitions, VRR and tearing
  where supported, fullscreen aspect behavior, and hardware night light.
  Include capture starting and stopping during fullscreen use.
- [ ] During longer sessions, note any input pauses, freezes, capture stalls,
  or memory growth that persists after closing a share or recording. Record
  what was running and what operation preceded the issue. Use the performance
  notes for repeatable timing measurements. [Performance investigations](PERFORMANCE.md)
- [ ] For release qualification, collect matched native idle, desktop, and
  gameplay runs. Record idle CPU/GPU work, frame timing and missed
  presentations, scanout coverage and fallback, and recovery after VT,
  hotplug, or suspend. Include the workloads, repetition count, hardware
  settings and builds behind each comparison. [Measurement method](PERFORMANCE.md#measurements-needed-first)

Record the date, Seaside revision, kernel, Mesa and renderer, monitor modes,
keyboard and audio devices, and app, portal, PipeWire, and WirePlumber
versions. For each failure, include the steps, expected and observed result,
and any relevant log or test recording. Mark checks as passed, failed, or
pending so the checklist reflects what actually ran.

Isolated application audio for a selected-window share is deferred beyond v1.
[Sharing scope](../PUBLIC_DOCUMENTATION.md#feature-boundaries)
