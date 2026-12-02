# Part 8 display and GPU behavior

Seaside remembers physical monitor assignments across connector changes when
the monitor identity can be matched. Automatic primary selection uses
advertised modes and stays on the selected display until it becomes
unavailable. Output settings continue to apply transactionally. Seaside
rechecks the hardware cursor plane after geometry or seat changes.
[Part 8 plan](PLAN.md) · [Seaside design](https://github.com/Zelmari/seaside/blob/77c0607ea900c6ccbd2da510c9ec141a34a2aba8/Specification/SEASIDE_SPEC.md)

Fullscreen uses the actual surface geometry and keeps the configured output
mode. The default `preserve` fits the content with black bars. `stretch`
fills the output. The scene supports fractional scale, presentation feedback,
DMA-BUF where the renderer can import it, and explicit DRM synchronization
where both the renderer and backend support timelines. Diagnostic queries show
the observed presentation path and capabilities. A rejected scanout or async
flip can fall back to composed or synchronized presentation.

Fullscreen and fitted views use projected buffers when the destination size
differs from the XDG window geometry. Buffer-local damage stays partial;
`wl_surface.damage` on a fractional viewport source is mapped rectangle by
rectangle before SHM upload, rounding outward in buffer texels and including
a one-texel filter margin. Native and projected scene nodes also account for
fractional crop edges in output pixels. Damage can cover a large part of the
destination when a single source texel is magnified. Texture imports can
still require a full upload. Mapped scanout omits the framebuffer damage hint
when the source and output coordinates differ. Composed frames, including
scanout retries, retain output-pixel damage.

An explicit attachment keeps its acquire point and release merger across
sync-object destruction and cached subsurface commits. Every output that
samples it contributes a release point; the fastest non-suspended output
paces frame callbacks and presentation. A backend without output timelines
composes these frames, transferring the render fence to the destination
DMA-BUF or waiting for completion when that transfer is unavailable.
CPU uploads wait for the acquire point to **signal**; submission alone is
insufficient. A NULL detach retires the attachment even with its controller
still live. GLES2 composition registers reads while the render pass is open.
If fence export fails after a draw, the compositor drains the drawing context
before signaling the missing point. If it cannot establish completion, the
registered read waits for a later fence on that renderer timeline.

Night light uses a hardware gamma LUT and starts off at a 4500 K target. Use
`seasidectl night-light on`, `off`, or `status`. The color ramp approximates
black-body channel gains. An output without a usable hardware LUT keeps its
current color and remains enabled. `seasidectl debug render` shows the
per-output presentation state and frame counters.

## Automated checks

- Run `tools/run-tests --jobs 2 --suite part8 --suite part6 --suite part7`.
  The Part 8 suite checks production mode selection, primary ranking, monitor
  matching and workspace restoration, adaptive-sync fallback and output
  rollback. Real headless clients check fractional-scale and presentation
  events, recovery from an injected rejected frame, fullscreen pixels and
  restoration, and popup, subsurface and pointer coordinates.
- `part8-native-viewport` exercises the TTY startup order and registration
  after a surface is mapped. A native window clip leaves 120 of 160 logical
  pixels visible from a one-texel source. Both destination-only and integral
  client viewports check the resulting fractional crop against a full repaint.
  Pixman also checks the neighboring column of an integral stretched crop,
  the last column of a 300-to-79 clip, and an uncropped three-pixel control.
- `part8-projection-sync` models absent, submitted and signaled SHM acquire
  points, live-controller detach and two-output release. For opt-in host
  qualification, use a private `XDG_RUNTIME_DIR` and an accessible render node:

  ```sh
  ninja -C build -j2 seaside-part4-fixture libseaside-projection-export-failure.so
  LD_PRELOAD="$PWD/build/libseaside-projection-export-failure.so" \
    build/seaside-part4-fixture projection-drm /dev/dri/renderD128
  build/seaside-part4-fixture viewport-drm /dev/dri/renderD128 gles2
  build/seaside-part4-fixture viewport-drm /dev/dri/renderD128 vulkan
  ```

  `projection-drm` uses a headless GLES2 output and real syncobjs. It rejects
  one render-fence export after drawing, checks the context drain, then waits
  for release on detach. To separate fence availability from signal, pass an
  inherited unsignaled sync_file fd in `SEASIDE_TEST_PENDING_SYNC_FILE` and a
  write fd in `SEASIDE_TEST_SIGNAL_PIPE`; the producer should signal after
  receiving `s`. `viewport-drm` compares physical changed pixels and a forced
  full repaint for the scale-1 and scale-2 native and projected viewport cases.
  Neither command opens a KMS output.

## Arch VM evidence from 2026-11-21

The full guest trial at `a68ff06e2301` passed 41 Meson checks and 251
GoogleTest cases. The passive DRM inventory check skipped because it had no
borrowed DRM descriptor. The real TTY separately confirmed KMS cursor plane
40, retained the same `foot` shell through a VT round trip, and returned to
the logged-in TTY on clean exit and on the induced PipeWire startup failure.

- `Virtual-1` accepted 90°, 180°, and 270° rotation with fractional scaling.
  Captures matched the transformed logical sizes. The runner observed a
  fresh KMS cursor-plane check after each transform. A bad mode edit preserved
  the configured state. The output switched to 640×480 and restored 1301×810.
- The fullscreen client produced black bars in preserve mode and filled the
  output in stretch mode. The output stayed at 1301×810. Real Wofi selection
  and PipeWire reception verified a 1301×810 monitor frame and a 264×176
  chosen-window frame. The client kept its identity and recovered focus after
  the chooser closed.
- The virtual gamma LUT accepted night-light enable and disable. The guest
  toggled it with the configured binding, changed the temperature through
  live config, and disabled it by IPC. The virtual output stayed usable. The
  VRR policies stayed fixed-refresh on the connector. Async flips were
  reported unsupported. The fullscreen sample recorded 32 composed frames
  with matching commit and presentation counts.

The guest ran kernel `7.3.5-arch1-1`, wlroots `0.20.2`, Wayland protocols
`1.50`, VirtualBox Guest Additions `7.2.22`, and `vmwgfx` DRM with Pixman.
The automatic renderer trial failed to initialize EGL and Vulkan on this
guest with 3D disabled. The passing trial selected Pixman explicitly.

## WSL2 software evidence

The unit, integration, runner and passive hardware suites passed 39 Meson
checks and 251 GoogleTest cases. The two installed portal tests skipped in
WSL2 and passed in the guest. The passive inventory check skipped in both
environments.

The separate ASan/UBSan build passed 26 Meson checks and 124 GoogleTest cases
across Parts 3, 6, 7 and 8 with leak detection enabled. The same two portal
tests skipped. The initial
unfiltered WSL2 run lacked the staged `wlr-protocols` pkg-config path for
baseline collection and reached the 240-second aggregate code-quality
timeout. The corrected software run used that pkg-config path. Standalone
clang-tidy passed for the changed translation units.

## Native Arch qualification still open

Native AMD trials cover real AMD renderer startup, cursor planes
and visual alignment, mixed-refresh hotplug and physical monitor identity,
resume, DMA-BUF import and explicit fences, direct scanout and frame pacing,
active VRR and async tearing, visible hardware night-light correction, and
Steam/Proton. Run the opt-in display evidence collector while exercising
those workloads. The existing Part 7 OBS, Discord and physical audio and key
tests remain in the checklist. [Native Arch desktop checklist](../../Research/NATIVE_ARCH_CHECKLIST.md)
