# Part 13 verification handoff

The `part13-desktop` branch implements the [Part 13 plan](PLAN.md). Commands,
configuration, and client compatibility are documented in the
[user guide](../../USER_GUIDE.md#control-the-session).

## Coverage

| Area | Evidence |
|---|---|
| Display order | Headless fixtures covered primary ownership on either side, logical widths after scale and rotation, disconnected selectors, replug, manual mode, invalid live reload rollback, pointer crossing, and edge drags. The row placement helper also ran with three synthetic outputs. |
| Playback | Real evdev event codes exercised playback and volume shortcuts in the input fixture. Two fake MPRIS players covered asynchronous selection, unsupported actions, and no-player behavior. Live configuration tests covered migration and persistent deletion of defaults. |
| Stacking and fullscreen | Two-output Pixman fixtures covered rendered overlap, dialog input, pinning, fullscreen panel and idle policy, and direct scanout resuming after an overlay clears. Both Dwindle and Scrolling were tested. |
| Fullscreen pointer lock | The two-output seat fixture used Alt+Tab key events with both centering settings. It checked cross-output and same-output return, held Alt and pointer buttons, relative motion, persistent and one-shot constraints, and partially and fully occluded lock regions. |
| Workspace tools | The headless fixtures covered dedicated Wayland launch connections, hidden dialogs and remaps, explicit no-follow moves, and a workspace becoming visible before map. Foot 1.28 mapped on a hidden workspace through the production spawn path. Scoped D-Bus activation was blocked. |
| Window PNGs | A hidden Wayland parent and same-title dialog were captured by exact ID. Tests verified PNG pixels, scale, remap, and rejection of stale metadata. An isolated XWayland probe captured a hidden X11 window before and after its pixels changed. |
| Private input | A two-output fixture verified private seat visibility, foreground hardware input, dialog targeting, stale frames, and held input release when paused or disconnected. Foot and Qt received clicks and keys. SDL passed with click-through enabled. The GTK 3 and GTK 4 probes reported `unsupported_client`. |

The combined `part13-background-acceptance` fixture maps a scoped client to
hidden workspace 8, saves a PNG, uses its metadata for a private-seat click,
and checks the changed PNG. Physical input, focus, pointer position,
workspaces, and clipboard contents stay with the foreground client. The
fixture calls the production connection, capture, and automation code
directly. CLI process launch and JSONL framing have separate coverage.

The playback key positions were checked against the manufacturer's V3
Windows-mode layout. Live key presses on a physical Fn keyboard remain to be
verified. [Keychron V3 key combinations](https://www.keychron.com/blogs/news/v3-key-combinations)

An isolated headless probe with Xwayland 24.1.15 and satellite
`0.8.3+seaside.d3d28048055d` observed persistent confinement from a
visible-cursor X11 grab with `confine_to`. Hiding the cursor during that grab
replaced confinement with a lock. A hidden-cursor warp into the pointer-focused
X11 window also created a lock. A visible-cursor warp, a grab without
`confine_to`, and hiding the cursor alone produced no constraint. Fullscreen
Alt+Tab and individual XWayland games still need real-session qualification.

## Arch guest

The Arch guest ran the installed Seaside 1.1.0-1 revision `dea6490` on TTY 1
with Pixman and kernel 7.3.6. The VMSVGA outputs were 1280×800 and 800×600.
The package came from the Arch recipe, passed checksum verification on
transfer, and had all 33 files present according to `pacman -Qk seaside`.

| Live check | Result |
|---|---|
| Output order | Hot reload placed the primary on the right, 480 logical pixels after the 90° rotated secondary at scale 1.25. Workspace and scratchpad ownership stayed with their outputs. A duplicate selector retained the last good layout. |
| Pointer and drag | VirtualBox relative mouse events crossed the reordered displays in both directions. Super+drag moved a tile from the right output to workspace 6 on the left. |
| Alt+Tab | With centering disabled, Alt release restored the off-centre surface point at approximately (190, 210). With centering enabled it restored (400, 300). The lock stayed released while Alt was held, and subsequent relative input reached the game fixture. |
| Fullscreen overlay | A real always-on-top window rendered over fullscreen content, received a button event, and released the game's pointer lock when it took focus. Toggling the flag by ID preserved focus. The second display kept its own window. |
| Background commands | The installed CLI launched Foot on hidden workspace 8, moved it to hidden workspace 7, and saved PNGs before and after a private-seat click and typing. A physical guest keystroke reached the foreground app, and automation rejected a stale frame and paused when the target workspace became visible. |

The normal Super+Enter shortcut also opened Foot. The two VirtualBox monitor
windows stayed on host workspace 4 during the checks. The guest session stays
open on TTY 1 with the original display order restored and idle display
power-off disabled in the test profile. No new Seaside coredumps were found.
Connector hotplug coverage is headless. Guest traces, PNGs, and staged packages
are in `test-artifacts/part13-vm/` in the integration worktree.
