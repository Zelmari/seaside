# Part 13 plan for desktop behavior and background computer use

Make display arrangement, playback shortcuts, window stacking, and fullscreen
focus predictable. Let scripts launch and operate supported apps on a chosen
workspace while the user keeps working on the same desktop.

## 1. Set the left-to-right display order

Add an optional `[monitors]` `left_to_right` list of the connector and identity
selectors reported by `seasidectl outputs`.

```toml
[monitors]
primary = "connector:DP-1"
left_to_right = ["connector:HDMI-A-1", "connector:DP-1"]
```

- Resolve the primary with the existing selection rules. Arrange the active
  outputs independently, in list order, using their logical widths after scale
  and rotation. In this example the primary is on the right and still owns the
  primary workspaces and scratchpad. Skip absent selectors and append unlisted
  displays in the existing deterministic auto order. Reject duplicate selectors,
  selectors that resolve ambiguously or claim the same active display, and
  combinations of the list with effective manual `position` coordinates. Use
  live config's last-good behavior and preserve the existing coordinate mode.
- Factor row placement over an arbitrary-length list. This release retains
  the current two-active-output limit. Enabling a third will also require
  generalizing DRM admission, workspace ownership and directional neighbor
  selection for pointer crossing and edge drags.
- Verify hot reload with the primary on either side, different resolutions,
  scale and rotation, unplug/replug, and invalid config rollback. Check focus,
  workspace ownership, scratchpad placement, pointer crossing and edge drag
  after reordering. Exercise the placement code with at least three synthetic
  outputs. [Output configuration](../../../src/output_config.cpp) ·
  [Cursor routing](../../../src/tty_drm.cpp) · [Workspace ownership](../../../src/window_manager.cpp)

## 2. Enable remappable playback keys by default

- Add play/pause, previous track, and next track actions to the existing
  shortcut dispatcher. Bind the standard XF86 media events, including those
  produced by Fn on keyboards that expose those events. Keep plain function
  keys available for apps and custom bindings. Reuse the async session bus to
  call MPRIS on one eligible player. Prefer a currently playing player, then
  the most recently active eligible player, with a stable tie-break. Handle
  missing players and unsupported actions without changing focus or delaying
  input dispatch. [MPRIS player interface](https://specifications.freedesktop.org/mpris/latest/Player_Interface.html)
- Update built-in defaults, the generated config, the example and the guide.
  Match legacy stock tables against their historical bindings and record the
  migration so a later deletion of the new bindings stays deleted. Preserve
  custom tables and document how to add or remap the actions in them. Verify
  the actual media key events, remapping and disabling, player selection with
  two fake MPRIS players, no-player behavior, and unchanged volume controls.
  Confirm the labels on at least one physical Fn keyboard.
  [Default bindings](../../../src/bindings.cpp) ·
  [Session bus](../../../src/session_bus.hpp)

## 3. Put focused tiles above ordinary floats and add always-on-top

- Use the locally focused window family on each displayed workspace to compute
  normal stacking. When a tile is focused, overlapping ordinary floats go
  behind the tiles. Focusing a float raises its family again. Keep dialogs
  above their parents and preserve the existing scrolling clips, drag previews,
  and focused-tile reveal over a maximized window. Keep the other output's
  stack stable. [Window projection](../../../src/window_manager.cpp)
- Give always-on-top its own toggle, keybind action, and window flag in CLI,
  IPC, and window events. Keep the existing `pinned` flag for visibility across
  workspaces. Let users combine the two. Always-on-top windows and their
  dialogs stack above maximized and fullscreen content even with keyboard focus
  elsewhere. Respect workspace visibility, including scratchpad behavior.
- Update fullscreen visibility and click handling along with scene ordering.
  When an overlay takes focus, retain the underlying fullscreen presentation
  and its panel, idle and refresh policies. Verify rendered pixels and input
  delivery for overlap, Alt+Tab, overlay clicks, close/unmap, and focus changes
  on both layouts and displays. Cover combined pinning and always-on-top, and
  verify that toggling always-on-top by ID preserves focus. Check that the
  overlay is composed above the game and fullscreen direct scanout can resume
  when it is gone. Verify pointer lock release when the overlay takes keyboard
  focus. [Scene ordering](../../../src/scene_bridge.cpp)

## 4. Restore fullscreen pointer lock on Alt+Tab

- Part 12 can acquire a fullscreen lock from the other output when
  `auto_center_on_lock` is enabled. With centring disabled, the ordinary path
  needs the pointer to be over the requesting surface. End the previous lock
  on focus loss and re-evaluate a visible fullscreen client's explicit lock
  request when the Alt+Tab selection is committed on Alt release. Defer lock
  acquisition and auto-centring during intermediate focus changes, including
  requests created during the cycle.
- Keep an eligible pointer position when centring is off. If the pointer is
  outside the returning game's lock region, restore a valid saved surface-local
  position or choose an eligible visible point. With centring on, prefer the
  centre if it qualifies. Respect the effective constraint region and scene hit,
  including an always-on-top overlay, and send pointer enter before activation.
  Keep the request pending if no point qualifies or a grab prevents acquisition.
  Preserve one-shot lifetime rules and ordinary Alt+Tab pointer behavior for
  windows without a lock request. [Input routing](../../../src/tty_input.cpp) ·
  [Focus cycle](../../../src/desktop.cpp) · [Part 12 handoff](../Part-12/HANDOFF.md)
- Extend the two-output fixture for both centring settings, same-output and
  cross-output return, held-Alt traversal, persistent and renewed one-shot
  requests, and release when switching away. Cover overlays that occlude the
  saved point or the entire eligible region. Verify ordinary fullscreen and
  confinement-only controls, real relative motion after reacquisition, and zero
  pointer events to the passive app during capture. Repeat with real Alt+Tab
  events in the two-monitor VM. Check which XWayland paths translate into a
  compositor-visible request before claiming game compatibility.

## 5. Make workspace launch, capture, and input scriptable

1. **Place before mapping.** Add a compositor-owned `seasidectl launch
   --workspace ID -- COMMAND …` that starts an app without following or
   activating it. Associate Wayland connections with the launch before the
   first toplevel is created, using a compositor-owned connection or listener
   scoped to that launch. Carry the workspace association through popups,
   transients and remaps. Check single-instance and D-Bus activated apps that
   may reuse a session outside the requested workspace. Require a compatible
   isolated launch or report that placement cannot be guaranteed. Add an
   explicit no-follow IPC/CLI move by window ID for an existing background
   window and its dialogs. Preserve the current follow action and avoid
   disturbing unrelated drags or active Alt+Tab cycles. In strict background
   mode, validate actual visibility at launch or move and again before
   presenting newly created windows. Restrict presentation paths outside the
   workspace, such as layer-shell surfaces and portal pickers, or use an
   isolated runtime when the task allows one. [Window creation](../../../src/desktop.cpp) ·
   [Workspace moves](../../../src/window_manager.cpp)
2. **Capture by window ID.** Add a script command such as `seasidectl window
   screenshot ID --output FILE`. Reuse the existing foreign-toplevel capture
   source and resolve the IPC window ID to the current mapped capture handle.
   Encode PNG in the client. Return size and surface-coordinate metadata with
   a frame geometry identifier so a macro can map pixels to an input point
   and detect a resize or remap. Keep capture free of a picker, desktop cursor
   movement, and clipboard updates. Exercise hidden native Wayland and XWayland
   windows, duplicate titles, scale and clipping, dialogs, and target loss.
   [Window capture](../../../src/window_capture.cpp) · [Part 7 handoff](../Part-07/HANDOFF.md)
3. **Prototype independent input.** Add an opt-in local automation connection
   scoped to a supported new or existing window and its dialog family. Prototype a
   compositor-owned seat with its own focus, pointer, button and modifier
   state. Hit-test within the selected surface tree and use window-local
   coordinates for clicks and scrolling. Route keyboard events separately from
   the physical seat. Reject stale frames, invalid or lost targets, and input
   to a window the user is actively using. Strict background mode also pauses
   when the target becomes visible on any output. Release held input on
   disconnect, cancellation or target loss. Test GTK, Qt and SDL clients with
   the extra seat, plus the XWayland bridge. Document supported clients and
   explicit errors for unsupported targets. Use an app API or a separate
   session when the requested workflow permits it. Apps that would interrupt
   the host with audio or notifications need app-level controls or an isolated
   session for quiet operation. [Physical seat input](../../../src/tty_input.cpp) ·
   [Local IPC](../../../src/ipc.cpp)

The acceptance test launches an app on a hidden numbered workspace, saves a
frame, clicks or types based on it, and saves the updated frame while physical
input reaches a foreground app on another workspace. Check focus and workspace
events and confirm that the host pointer, clipboard, shortcuts and display
state remain available throughout. Exercise concurrent user input, app reuse,
follow-up dialogs, stale IDs, resize, and the user switching into the target
workspace mid-run. Update the computer-use skill once the tested commands and
compatibility are available.

## Implementation order

1. Land monitor ordering and playback keys independently.
2. Land window stacking and fullscreen overlay behavior, then Alt+Tab lock
   reacquisition. Run the joint overlay and lock tests before release.
3. Land workspace launch and no-follow move, then exact window capture. Qualify
   independent input on representative apps before exposing the macro interface
   and documenting its supported targets.
