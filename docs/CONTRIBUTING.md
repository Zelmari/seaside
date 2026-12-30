# Build, test, and contribute

Use a Linux development environment with GCC C++23, Meson and Ninja. Work
from the root of a Git checkout. The Arch package recipe declares the
runtime libraries and commands, build dependencies, and test dependencies.
The [package build instructions](user-guide.md#build-and-install-from-source)
prepare those dependencies on Arch. A development build also uses the
private X11 bridge. The preparation command below downloads the
pinned upstream source and locked Rust dependencies, applies Seaside’s
patches in `packaging/xwayland-bridge/`, and caches the executable for use
across build directories.
On Arch, install `rust`, `clang`, `patch`, `libxcb` and `xcb-util-cursor` to
build it. GDB is useful for interactive debugging.

## Build and test

```sh
tools/prepare-xwayland-bridge
tools/prepare-xwayland-bridge --check
meson setup build --buildtype=debug
meson compile -C build
meson test -C build --print-errorlogs
```

These commands configure a debug build, build the tools and fixtures, and run
the registered tests. The Arch package prepares the bridge automatically.
To supply an already-prepared copy in another location, pass
`-Dxwayland_bridge=/absolute/path/to/seaside-xwayland-satellite` to Meson.
Use `meson setup --reconfigure build` when changing
options in an existing build directory. Meson resolves system dependencies
locally and uses `wrap_mode=nodownload`. The Arch package and the Ubuntu
source installation below install the default wallpaper and portal
configuration. [Install Seaside](user-guide.md#install)

The compositor and its fixtures link a private wlroots 0.20.2 with the scene
transform-feedback and rounded-corner patches in `subprojects/packagefiles`.
Meson verifies and unpacks the bundled source archive offline. Its library installs under
`lib/seaside/`; system wlroots packages and headers remain independently usable.
The Arch build needs `glslang`, `vulkan-headers` and `hwdata` for this library.

Meson reuses `subprojects/wlroots-0.20.2` across build directories. If setup
reports a stale extraction after switching revisions, preserve the old source
tree and rerun setup from the repository root:

```sh
backup=$(mktemp -d ./wlroots-backup.XXXXXX) &&
  mv -- subprojects/wlroots-0.20.2 "$backup/" &&
  meson setup --reconfigure build
```

For a new build directory, rerun the original `meson setup` command instead.
The bundled archive and current patch recreate the source tree offline. Any
local edits remain in the backup for comparison or reapplication.

The built-in cursors are drawn by `src/cursor_art.cpp`. The compositor calls it
directly, and `seaside-cursor-theme` writes the same shapes as an XCursor theme
when Meson installs. After changing a shape, look at all of them on light and
dark backgrounds with `build/seaside-cursor-theme --sheet cursors.png`.

Handwritten sources use C++23. Meson also compiles Wayland scanner output as C.
The `wlr_*_compat.hpp` headers adapt wlroots and generated layer-shell headers
for C++ consumers. Keep the compatibility macros scoped to those includes.
For a separate Clang build, run
`CC=clang CXX=clang++ meson setup build-clang --buildtype=debug`, then
`tools/run-tests --build-dir build-clang`.

Use the project runner for regression evidence. It configures and builds,
collects the dependency baseline, discovers individual GoogleTest cases, runs
Meson tests, and retains bounded results in `test-results/`. A full run
includes formatting and static analysis. Use `--suite` to select a Meson
suite and `--jobs` to cap build and test concurrency.

```sh
tools/run-tests --jobs 2
tools/run-tests --jobs 2 --suite part10
```

Use `--buildtype release` or `--buildtype debugoptimized` with a separate
`--build-dir` to test an optimized build. On a development host with the Arch
portal packages staged in a separate root, set `SEASIDE_TEST_PORTAL_PREFIX`
to that root's `usr` directory. The three real portal checks then use the
staged binaries and report a failure if a required tool is missing.

Read the run's `summary.txt` first. `summary.json` records the same outcomes
in machine-readable form and links to more detailed logs. Use
`tools/check-code --build-dir build` to rerun formatting and static analysis
with the build's compilation database. For an interactive debugging session,
run `gdb --args build/seaside-server-tests` after building that target.

Use a separate build directory to rerun parser, state and lifetime checks
under AddressSanitizer and UndefinedBehaviorSanitizer.

```sh
meson setup build-sanitize -Db_sanitize=address,undefined
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
  tools/run-tests --build-dir build-sanitize --jobs 2 --suite unit --suite integration
```

Record the relevant case IDs and outcome (`pass`, `fail`, `skip`, or
`blocked`) and keep any reason for a missing result. Offscreen tests cover
software and client protocols. Use the recorded evidence for each environment when describing
support. [Verification and support](support.md#tested-environments)

To check a real session, install the build on a test machine or VM and run
[`tools/session-smoke`](#smoke-test-an-installed-session) inside it. Two
scripts in `tests/session/` also run inside a live session:
`part12_frame_pacing.py` measures a Wayland client's presentation timing, and
`part12_browser_vm.py` checks the default-browser handling with isolated
browser stubs. Run either with `--help` for its options.

### Benchmarks

Benchmarks are executables named `seaside-bench-<topic>`, with sources under
`tests/bench/`. Register each one with Meson `benchmark()` and build it by
default. A benchmark runs headless without a GPU, finishes in under 20 seconds
and exits with status 0. It prints only JSON lines on standard output, one
object per metric:

```json
{"bench":"<topic>","metric":"<snake_case>","value":12.5,"unit":"us","better":"lower"}
```

`bench` matches the executable's topic. `better` is `lower` or `higher`, or
`none` for an informational value such as the scheduling priority obtained.
Metrics with the unit `count` are integers and should be deterministic. A
timing is a median that the benchmark computes itself. Diagnostics go to
standard error.

```sh
tools/bench --build-dir build
tools/bench --baseline build-main --candidate build --format markdown
```

The first command runs each benchmark five times on one CPU and prints the
median, minimum and maximum of every metric. The second runs both builds in
alternating order each round and gives each metric a verdict. Any change in a
count against its direction is `worse`. A timing is `worse` or `better` only
when its median changes by more than `--noise` percent (default 5). A count
that varied between rounds is listed in a warning and judged like a timing.
A timing with a zero baseline and a nonzero candidate is `incomparable`, and
a `none` metric is shown as `info` and never fails a comparison. Use
`--format markdown` for pull request descriptions and `--fail-on-worse` to
exit with status 1 on any regression. A crash, timeout or malformed line is
reported and gives exit status 2. `tools/bench --help` lists every option.

The benchmarks measure CPU cost and event counts of compositor paths in a
headless session. They do not measure display latency, which needs real
hardware. These results come from a 32-thread WSL2 machine with no GPU, for
Seaside 2.0 against 1.4.0. Counts are exact; timings are medians of 7 rounds.

| Path | 1.4.0 | 2.0 |
|---|---|---|
| Input waiting while a frame is built, time to reach the client | 264 µs | 4 µs |
| Tearing frames kept when the pointer is locked (out of 600) | 10 | 599 |
| Tearing frames kept while the cursor moves (out of 600) | 0 | 400 |
| Fullscreen games without a tearing hint torn under `tearing = "always"` (out of 600) | 0 | 600 |
| Render passes for a cursor-only frame | 1 | 0 |
| Hit-tests per confined pointer motion | 4 | 2 |
| Empty `wl_pointer.frame` events per fullscreen commit | 2 | 0 |
| Layout passes per window-move report | 1 | 0.05 |
| Blocking commits for 8 fullscreen enter/leave cycles with adaptive sync | 16 | 0 |
| Resize configures to other windows per fullscreen transition | 7 | 0 |
| Layout passes when a notification appears and goes over a fullscreen game | 3 | 0 |
| Time one IPC client holds the event loop per turn (median) | 490 µs | 244 µs |
| Window capture tick at 500 Hz | 16 ms | 2 ms |
| Scanout-format switch for a fullscreen client at 60 Hz | 465 ms | 96 ms |

## Build and install on Fedora 45

Install the native toolchain, libraries, and session tools.

```sh
sudo dnf install gcc gcc-c++ git meson ninja-build pkgconf-pkg-config python3 rust cargo clang \
  clang-tools-extra gdb patch glslang vulkan-headers hwdata-devel libevdev-devel \
  wayland-devel wayland-protocols-devel wlr-protocols-devel pixman-devel libdrm-devel \
  libinput-devel gtest-devel tomlplusplus-devel json-devel libxkbcommon-devel libXau-devel \
  systemd-devel pipewire-devel libpng-devel turbojpeg-devel libwebp-devel pango-devel \
  glib2-devel libdisplay-info-devel libliftoff-devel libseat-devel libglvnd-devel \
  mesa-libgbm-devel vulkan-loader-devel lcms2-devel libxcb-devel xcb-util-wm-devel \
  xcb-util-errors-devel xcb-util-renderutil-devel xcb-util-cursor-devel \
  xorg-x11-server-Xwayland-devel foot wofi grim slurp wl-clipboard xdg-utils \
  desktop-file-utils dbus-daemon pipewire wireplumber xdg-desktop-portal-wlr xdg-desktop-portal-gtk
```

From the source checkout, prepare the bridge, build Seaside and install the
build into Fedora's system paths.

```sh
tools/prepare-xwayland-bridge
meson setup build --prefix=/usr --sysconfdir=/etc --libdir=lib64 --libexecdir=libexec --buildtype=release
tools/run-tests --build-dir build
sudo meson install -C build --no-rebuild
```

Sign in on the active local virtual console and start
`kmscon-launch-gui seaside` in the foreground on Fedora's default KMS
console. Follow the [session instructions](user-guide.md#start-and-exit)
for display and renderer setup.

To create a Fedora RPM from the compiled release tree, install `rpm-build`
and run `packaging/fedora/build-package build OUTPUT_DIRECTORY`.

## Build and install on Ubuntu 26.04 LTS

Install the build and desktop dependencies with APT.

```sh
sudo apt-get update
sudo apt-get install --no-install-recommends \
  git build-essential meson ninja-build pkg-config rustc cargo clang clang-format clang-tidy gdb \
  wayland-protocols libwayland-dev libdrm-dev libpixman-1-dev libxkbcommon-dev \
  libdisplay-info-dev libliftoff-dev libseat-dev libudev-dev libevdev-dev libinput-dev \
  libsystemd-dev hwdata libegl-dev libgles-dev libgbm-dev libvulkan-dev glslang-tools liblcms2-dev \
  libxcb1-dev libxcb-composite0-dev libxcb-ewmh-dev libxcb-icccm4-dev libxcb-render0-dev \
  libxcb-res0-dev libxcb-xfixes0-dev libxcb-errors-dev libxcb-dri3-dev libxcb-present-dev \
  libxcb-render-util0-dev libxcb-shm0-dev libxcb-xinput-dev libxcb-cursor-dev libxau-dev \
  libgtest-dev libtomlplusplus-dev nlohmann-json3-dev libpipewire-0.3-dev libpng-dev \
  libturbojpeg0-dev libwebp-dev libpango1.0-dev libglib2.0-dev desktop-file-utils \
  xwayland foot wofi grim slurp wl-clipboard xdg-utils dbus-user-session pipewire wireplumber \
  xdg-desktop-portal-wlr xdg-desktop-portal-gtk
```

The Ubuntu 26.04 packages `grim` 1.4 and `xdg-desktop-portal-wlr` 0.8.1
need updates for hidden-window PNG capture and PipeWire 1.6 screen sharing,
respectively. If those versions are installed, build and install the local
backport packages before using those features or running the full integration
suite. The backport script verifies the pinned upstream revisions and creates
APT-installable packages in the requested output directory.
[grim 1.5.0](https://gitlab.freedesktop.org/emersion/grim/-/tags/v1.5.0) ·
[Portal backend releases](https://github.com/emersion/xdg-desktop-portal-wlr/releases)

```sh
sudo apt-get install --no-install-recommends libinih-dev libjpeg-turbo8-dev scdoc systemd-dev
runtime_debs=$(mktemp -d)
packaging/ubuntu/prepare-runtime "$runtime_debs"
sudo apt-get install "$runtime_debs"/*.deb
```

Use the system prefix for the desktop integration files and run the installed
compositor from a logged-in local text console. In a VirtualBox guest with
VMSVGA, use the Pixman renderer for the TTY trial.

```sh
tools/prepare-xwayland-bridge
tools/prepare-xwayland-bridge --check
meson setup build --prefix=/usr --sysconfdir=/etc --libexecdir=libexec --buildtype=debugoptimized
tools/run-tests --build-dir build --jobs 4
sudo meson install -C build --no-rebuild
WLR_RENDERER=pixman seaside
```

To create a Seaside DEB, configure the same build with
`--libdir="lib/$(dpkg-architecture -qDEB_HOST_MULTIARCH)"`, compile it, then
run `packaging/ubuntu/build-package build OUTPUT_DIRECTORY`. For a release,
provide the runtime backports from `packaging/ubuntu/prepare-runtime` alongside
the Seaside package.

## Publish a release

Releases are built and published by GitHub Actions
(`.github/workflows/release.yml`), so any computer that can push a tag can
make one. Set the version in `meson.build` and `packaging/aur/PKGBUILD`,
commit, then push a matching tag:

```sh
git tag -a v2.2.0 -m "Seaside 2.2.0" && git push origin v2.2.0
```

The workflow checks that the tag matches `meson.build`. It builds the Arch,
Fedora 45 and Ubuntu 26.04 packages from the tag in clean containers, so they
link current libraries. It creates the GitHub release with `SHA256SUMS`, then
signs the Arch package into the `[seaside]` pacman repository. To write the
release notes yourself, draft a release for the tag before pushing it. The
workflow adds the packages to the draft, and you publish it with
`gh release edit v2.2.0 --draft=false --latest`. Otherwise it generates notes
from the commits and publishes the release itself.

Every download is called `NAME-VERSION-PLATFORM-x86_64.EXT`, for example
`seaside-2.2.0-fedora45-x86_64.rpm`; the source archive is
`seaside-2.2.0-source.tar.gz`. The workflow renames the packages when it
collects them, and `install.sh` finds them by these names. The versions inside
the packages do not change, and the pacman repository keeps the name that
`makepkg` gives.

To test the workflow without touching the real release or repository, run it
from the Actions tab ("Run workflow") with test names, for example
`release_tag: ci-test` and `repo_release: repo-ci-test`. Delete both releases
and tags afterwards.

The `[seaside]` repository is the GitHub release tagged `repo`, and it holds
only the newest package. Its signing key is the repository secret
`SEASIDE_REPO_SIGNING_KEY`. The key's fingerprint is pinned in `install.sh`,
and its public half is `packaging/repo/seaside-repo.asc`. Keep an offline
backup of the secret key: GitHub secrets cannot be read back.

To publish by hand instead, with the key in `~/.local/share/seaside-repo/gnupg`
(or `SEASIDE_REPO_GNUPGHOME`):

```sh
packaging/prepare-source /tmp/seaside-stage
sudo packaging/repo/build-package /tmp/seaside-stage
packaging/repo/publish /tmp/seaside-stage/seaside-*-x86_64.pkg.tar.zst
```

## Smoke-test an installed session

`tools/session-smoke` checks a running, installed Seaside session. Run it
as the session's user from another shell, for example over SSH, while Seaside
runs on a local console. It prints one line per check and exits non-zero if
any check fails. It opens its own terminals on workspaces 3 to 5, closes
them afterwards, and restores every setting it changes.

```sh
tools/session-smoke                              # about 20 seconds
tools/session-smoke --input                      # adds a virtual keyboard and mouse
tools/session-smoke --input --disruptive         # adds recovery, VT and idle checks, about 90 seconds
```

The default run covers IPC status and integrations, outputs and the hardware
cursor, private socket and X11 cookie permissions, the session environment
seen by systemd user services, portal ownership, window states, tiling
operations, workspaces and the scratchpad, background launches, window and
output capture, file descriptor and memory leaks over repeated captures, an
authorized X11 connection, CLIPBOARD and PRIMARY transfers between X11 and
Wayland, night light, tearing and adaptive sync, keybindings, event order and
window lifecycle events, a stalled event subscriber, and frame presentation
and tracing.

`--input` needs passwordless `sudo` for `/dev/uinput`. It presses
Super+Return, Super+F and Super+Shift+F, takes and removes a Super+Shift+S
screenshot of each monitor, which clears the clipboard, turns the clipboard
history on to pick an entry with Super+V and then off again, moves a 500 Hz
mouse, and presses the volume and mute keys when there is a default audio
output. `--disruptive`
also needs passwordless `sudo`. It kills the screen-sharing portal and the
Xwayland bridge and expects both to come back, switches to another console and
back, and waits for the display to sleep after a one-minute idle timeout.
Do not use the machine while it runs.

The harness needs `python3`, and the packaged `seasidectl`, `foot`, `grim`,
`wl-clipboard` and GTK 3, which the packages pull in.

Before announcing a release, install it on clean Arch and CachyOS systems
with the README's one-line installer, start `seaside` on the console, and
run `tools/session-smoke --input --disruptive`.

## Build in a clean Arch chroot

Use Arch's `devtools` and a fresh root with `base-devel` for a package
qualification run. `mkarchroot` initializes the base root. Run the preparation
script from the project checkout, then run `makechrootpkg` from the resulting
staging directory. It uses a clean working copy and runs `makepkg` as an
ordinary user. `makepkg --verifysource` checks the Seaside and X11 bridge
source archives before building. [mkarchroot manual](https://man.archlinux.org/man/mkarchroot.1.en) · [makechrootpkg manual](https://man.archlinux.org/man/makechrootpkg.1.en) · [makepkg manual](https://man.archlinux.org/man/makepkg.8.en)

```sh
sudo pacman -Syu --needed base-devel devtools git
chroot=$(mktemp -d)
sudo mkarchroot "$chroot/root" base-devel
staging=$(mktemp -d)
packaging/prepare-source "$staging" "$(git rev-parse HEAD)"
cd "$staging"
makepkg --verifysource
makechrootpkg -c -r "$chroot"
for package in ./*.pkg.tar.*; do
  case "$package" in *.sig) continue ;; esac
  pacman -Qip "$package"
  pacman -Qlp "$package"
  bsdtar -xOf "$package" .BUILDINFO
  sha256sum "$package"
done
```

Resolve any failing command before continuing. The final commands inspect
package metadata, list installed paths and print the checksum to record
with the candidate. Development package versions include the commit count and
full Git SHA. Stable packages use the version in `meson.build`.
Retain the staged recipe and source archive, the build
log, built archive, revision, repository or snapshot details, dependency
versions and checksums. The archive's `.BUILDINFO` records the clean chroot's
actual package inputs. `tools/record-baseline --build-dir build --output
test-results/baseline.json` records compiler and protocol details for the
build directory it is run against. Describe any missing build inputs.

Install the package in a clean or disposable Arch environment to verify
package ownership and runtime dependencies independently of the build.
Copy the archive into that environment and set `package` to its path. Compare
the first command’s digest with the published SHA-256 checksum before running
the installation commands.

```sh
sha256sum "$package"
sudo pacman -U "$package"
pacman -Qk seaside
pacman -Qoq /usr/bin/seaside /usr/bin/seasidectl
```

Use a test account on the guest's logged-in local console and follow the
[user guide](user-guide.md#start-and-exit). Verify first launch, `foot`,
return to the same terminal across a VT switch, and a clean exit. Use the
[sharing steps](user-guide.md#use-applications-and-sharing) to exercise the
portal. For package lifecycle tests, record the generated config's checksum
and compare it after reinstall and removal in the disposable environment.
Record the exact package revision, guest driver and renderer with the results.
[Native hardware checks](support.md#native-hardware-checks)

## Share changes and evidence

Keep each change focused and add an acceptance or regression check where
practical. Use a short Conventional Commit subject such as
`fix(capture): preserve the selected source on workspace change`.

Explain what the change fixes, how to reproduce or verify it, and what
remains open. Include the revision, package version when installed, exact
commands, relevant test case names and results, and the versions of the dependencies
or apps involved. For display issues also include the output mode, kernel,
renderer, backend, and GPU. Use a short local trace only for a relevant
problem. [Troubleshooting and trace export](user-guide.md#troubleshoot)

| Destination | What belongs there |
|---|---|
| Git | Source, tests and intentional fixtures, the package recipe, project assets, canonical configuration, guides, and concise evidence with reproduction steps |
| Release assets | The built archive, checksum, exact source revision, and build provenance needed to check or reproduce that candidate |
| Local or approved test storage | Build trees, generated archives, test reports and captures, working traces and logs, maintainer-specific instructions, machine inventories, user config, and state |

Use `git status --short` and `git check-ignore -v PATH` to check which paths
would be shared and which rule ignored an output. Store generated work under
an ignored build, `test-results/`, or `test-artifacts/` directory, or use a
temporary directory. Before sharing a log, trace or screenshot, inspect it
and keep the excerpt relevant to the issue. Remove tokens,
user or device identifiers, machine-specific paths, and unrelated desktop
content. Keep credentials out of documentation and shared test evidence.
Keep reusable anonymized inputs as intentional test fixtures.

## Keep the documentation current

| Document | Purpose |
|---|---|
| [README](../README.md) | Starting point, short first session and qualification status |
| [User guide](user-guide.md) | Install, use, configure and troubleshoot the actual workflow |
| [Socket reference](ipc.md) | Every method and event of the local socket, for scripts and AI agents |
| [Verification and support](support.md) | Tested environments, feature boundaries and open native checks |
| [Contributing](CONTRIBUTING.md) | Build and regression commands, package reproduction and publication policy |
| [Example configuration](config.example.toml) | Complete example and defaults for the user configuration, installed as `config.example.toml` |

Update examples and reader-facing instructions when a supported workflow
changes. Close a release gate only after the required test passes in its
intended environment, and update the support status to match.

A new method, parameter or event of the socket needs an entry in the
[socket reference](ipc.md), with an example. The `part6-ipc-docs` test fails
without one. It does not check result fields, so describe a new one yourself.

When you run a native hardware check, record the date, Seaside revision,
kernel, Mesa and renderer, monitor modes, keyboard and audio devices, and app,
portal, PipeWire, and WirePlumber versions. For each failure, include the
steps, expected and observed result, and any relevant log or test recording.
Mark checks as passed, failed, or pending so the record reflects what actually
ran. Inside a running session, the read-only display collector records display
and presentation state around a labelled trial:

```sh
python3 tests/hardware/part8_display.py 'fullscreen before sharing' --seconds 5
```
