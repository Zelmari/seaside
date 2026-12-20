# Seaside

Seaside is a Wayland compositor for Linux. It starts from a logged-in
Linux console and provides tiling or floating windows, workspaces, live TOML
configuration, and the `seasidectl` command-line client. Dwindle is the default
tiling layout. Scrolling columns are also available. You can add your own
Wayland panel or keep the default empty desktop.

The release page provides x86-64 packages for Arch Linux, Ubuntu 26.04 LTS,
and Fedora 45. An Arch VirtualBox guest has
verified TTY startup, two-display window management, fullscreen pointer-lock
recovery, hidden-workspace automation, virtual display power, and portal
capture.
Native AMD display, gaming, and application compatibility checks are still
open. [Verification and support status](Specification/PUBLIC_DOCUMENTATION.md)

## Install or upgrade on Arch

On x86-64 Arch Linux, paste this block into a Bash terminal. It updates Arch,
downloads the latest stable Seaside release, verifies its checksum, and
installs it with pacman. Use the same block for a first install or an upgrade.

```bash
(
  set -euo pipefail
  sudo pacman -Syu --needed curl jq

  downloads=$(mktemp -d)
  trap 'rm -rf -- "$downloads"' EXIT
  cd "$downloads"

  release_info=$(curl -fsSL 'https://api.github.com/repos/Zelmari/seaside/releases/latest' |
    jq -er '[
      .tag_name,
      ([.assets[].name | select(test("^seaside-[0-9][A-Za-z0-9._+-]*-x86_64\\.pkg\\.tar\\.zst$"))] |
        if length == 1 then .[0] else error("Expected one Seaside Arch package") end)
    ] | @tsv')
  IFS=$'\t' read -r tag package <<< "$release_info"
  release="https://github.com/Zelmari/seaside/releases/download/$tag"
  curl -fsSL --fail-early -O "$release/$package" -O "$release/SHA256SUMS"
  awk -v package="$package" '$2 == package' SHA256SUMS | sha256sum --check --strict
  sudo pacman -U "./$package"
)
```

After upgrading, save your work, run `seasidectl exit`, and start `seaside`
again from the TTY to use the new version. Pacman keeps your user configuration.
[Release notes](https://github.com/Zelmari/seaside/releases) ·
[System requirements](Specification/USER_GUIDE.md#install-on-arch) ·
[Build from source](Specification/USER_GUIDE.md#build-and-install-from-source)

## Install or upgrade on Ubuntu or Fedora

Download the package for your distribution and `SHA256SUMS` from the same
[release](https://github.com/Zelmari/seaside/releases/latest). On Ubuntu,
also download the release's `grim` and `xdg-desktop-portal-wlr` backports.
In the download directory, verify the files and run the command for your
distribution.

```sh
sha256sum --check --strict --ignore-missing SHA256SUMS
# Ubuntu 26.04 LTS
sudo apt install ./seaside_*_amd64.deb ./grim_*_amd64.deb ./xdg-desktop-portal-wlr_*_amd64.deb
# Fedora 45
sudo dnf install ./seaside-*.fc45.x86_64.rpm
```

On Fedora's KMS console, start Seaside with `kmscon-launch-gui seaside`.
[Console and renderer setup](Specification/USER_GUIDE.md#start-and-exit)

## Start a session

1. Log into an active Linux virtual console (TTY) as your normal user and
   run `seaside` in the foreground. The default desktop is black with no
   windows. Press **Super+Enter** to open the `foot` terminal. **Super** is
   usually the Windows or Meta key.
2. Edit the generated `~/.config/seaside/config.toml` to change settings and
   shortcuts, or run `seasidectl status` in `foot` to inspect the session.
   Run `seasidectl exit` in `foot` to return to the original console.
   [Configuration and shortcuts](Specification/USER_GUIDE.md#configure-seaside) · [Command reference](Specification/USER_GUIDE.md#control-the-session)

In VirtualBox with 3D acceleration disabled, launch with
`WLR_RENDERER=pixman seaside`. [Startup help](Specification/USER_GUIDE.md#start-and-exit)

## Benchmarks

The `seaside-bench-*` programs measure CPU cost and event counts of
compositor paths in a headless session. They do not measure display latency,
which needs real hardware. After a build, run `tools/bench --build-dir build`,
or compare two builds with
`tools/bench --baseline build-main --candidate build`.
[Benchmark contract](Specification/CONTRIBUTING.md#benchmarks)

Results on a 32-thread WSL2 machine with no GPU, against Seaside 1.4.0.
Counts are exact; timings are medians of 7 rounds.

| Path | 1.4.0 | Now |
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

## Find what you need

- [Troubleshoot startup, output, or capture](Specification/USER_GUIDE.md#troubleshoot)
- [Use X11 apps, audio, and screen sharing](Specification/USER_GUIDE.md#use-applications-and-sharing)
- [Build, test, and contribute](Specification/CONTRIBUTING.md)
- [Development handoffs and native checklist](Specification/README.md)

Seaside is licensed under the [MIT License](LICENSE). Third-party dependencies
retain their own licences.
