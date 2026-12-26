# Verification and support

Seaside targets Arch Linux and CachyOS on a logged-in local console, with
packages for Ubuntu 26.04 LTS and Fedora 45. Native release
qualification uses AMD graphics on physical hardware. A participating output
needs a driver that can put the cursor on a hardware plane. The native release
checks remain open. [Install prerequisites](user-guide.md#install) · [Native hardware checks](#native-hardware-checks)

## Tested environments

| Environment | Evidence recorded | Release context |
|---|---|---|
| Arch development builds | Unit tests and real clients on offscreen Wayland outputs. Coverage includes configuration, layouts, IPC, sharing, layer-shell, idle inhibition, and trace export. | The source-tree fixtures exercise software behavior. |
| Fresh minimal Arch Linux and CachyOS guests | Each release is installed with the [one-line installer](user-guide.md#install-with-one-command) on a clean system with a zsh login and checked with `tools/session-smoke --input --disruptive`: IPC, outputs, permissions, the systemd session environment, portal ownership, window states, tiling, workspaces, scratchpad, capture and capture leaks, X11, the X11 and Wayland clipboard, display settings, bindings, events, frame tracing, real keyboard, media key and 500 Hz pointer input, portal and Xwayland recovery, VT switching, and display sleep and wake. | Covers the published packages and installer on VirtualBox. |
| Ubuntu 26.04 LTS and Fedora 45 containers | The one-line installer downloads, verifies and installs the latest release with all dependencies. | Package installation only; sessions on these distributions are not yet started in CI. |
| Arch VirtualBox guest | Real TTY start and exit, virtual cursor placement, application/workspace behavior, portal capture and audio routing with test clients, live config, display sleep and wake, and service recovery. The guest uses `vmwgfx` with the Pixman renderer. | Coverage is scoped to the virtual device and the cases recorded in the guest reports. |
| Disposable Arch package-test guest | The installed release candidate package passed first use, VT return, media keys and playback, monitor and chosen-window capture, X11 restart, bounded stability, and package reinstall and removal. | The independently rebuilt candidate is ready for native testing. |
| Native Arch with AMD graphics | Test actions and the read-only display collector are available. | Real AMD renderer and cursor paths, DMA-BUF and explicit sync, scanout, VRR and tearing, night light, mixed outputs and hotplug, suspend/resume, physical audio and input, Steam/Proton, and OBS/Discord compatibility remain [open](#native-hardware-checks). |

The installed session provides compositing, layouts, local control, Wayland
layer-shell support, a window list for taskbars, workspace buttons for bars,
standard session locking for lock screens, and integrations for external clients. An optional panel or launcher can run separately. Seaside starts checking login services when the Wayland desktop becomes usable.
The session reports and retries portal, user bus and PipeWire failures at startup
and during operation.
[How to start and exit](user-guide.md#start-and-exit)

## Feature boundaries

- **Graphics.** Direct scanout, variable refresh, tearing, explicit sync and
  hardware night light depend on the output, driver and workload. A display
  without a usable hardware cursor plane is disabled. `seasidectl outputs`
  and `seasidectl debug render` expose observed state.
- **Sharing.** The portal chooser and audio routing run in external services.
  Actual OBS and Discord results belong to the native hardware checks and must
  name the application version and path tested. Isolated audio for one
  selected application is deferred.
- **Session and platform.** Seaside starts in the foreground on a local Arch
  TTY. The recovery and input behavior in other environments depends on their
  seat, service manager and graphics stack. Display-manager integration is
  outside the current release scope.
- **Locking.** Seaside hides the desktop and takes the password from lock
  screens such as `swaylock`. It has no lock screen of its own. The lock keeps
  out people at the computer, not other programs that run as your user. If
  Seaside itself ends, the console it was started from is open unless you start
  it with `exec seaside`. [How to lock the screen](user-guide.md#lock-the-screen)

## Native hardware checks

These checks run on native Arch with AMD graphics and physical devices. They
are still open. [How to record results](CONTRIBUTING.md#keep-the-documentation-current)

- **First login.** Install the release package, start from the logged-in TTY,
  open `foot`, and exit to the same TTY. Check the hardware cursor, resolution,
  refresh rate and scale on every enabled output, and recovery after a VT
  switch and after suspend and resume.
- **Window handling and configuration.** Focus and input while tiles open on
  one or two outputs, floating resize with a child dialog, live config edits
  through the usual editor and filesystem, and trace export.
- **OBS and Discord sharing.** Whole-monitor, Wayland-window and X11-window
  sharing, closing a shared window, and desktop audio, checked separately in
  each app.
- **Physical audio and keys.** Speaker, headphone and microphone use, switching
  devices, and the volume and mute keys including Fn combinations.
- **Display.** Hardware cursor planes across scales, rotations and outputs;
  mixed refresh rates, hotplug and workspace restoration; DMA-BUF and explicit
  sync; direct scanout; VRR and tearing with Steam/Proton; and hardware night
  light.
- **Idle and suspend.** Per-monitor display sleep and wake, idle inhibition,
  suspend and resume with clients open, and an external panel or launcher on
  a multi-monitor layout.
- **Main desktop use.** Everyday browser, chat, terminal and X11 apps,
  clipboard and drag-and-drop, fullscreen games, and longer sessions watched
  for input pauses, capture stalls or memory growth.
