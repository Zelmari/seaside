# Seaside

A tiling-first Wayland compositor for Linux. Seaside starts from a text
console and gives you tiling or floating windows, workspaces on every
monitor, a scrolling layout, optional animations, live TOML configuration, and
a command-line control client, `seasidectl`.

![Seaside with Neovim, btop and terminals tiled on one workspace](docs/assets/hero.png)

## Install

On a text console (TTY), logged in as your normal user, type:

```sh
curl -L zelmari.github.io/seaside/i | bash
```

**Restart your PC once after installing**, so audio and screen sharing work.
Then log in on the text console again and type `seaside` to start it. Press
**Super+Enter** for a terminal.

This works on x86-64 **Arch Linux**, **CachyOS**, **Ubuntu 26.04 LTS** and
**Fedora 45**. On Arch and CachyOS, Seaside then updates with the rest of the
system through `sudo pacman -Syu`. On Ubuntu and Fedora, run the same command
again to update. On Fedora's default console, start it with
`kmscon-launch-gui seaside`.

![The installer finishing on Arch Linux](docs/assets/install.png)

The installer verifies what it downloads. Arch and CachyOS use a signed pacman
repository, and Ubuntu and Fedora packages are checked against the release's
checksums. [What the installer does, manual install and uninstall](docs/user-guide.md#install)

## Features

The recordings below have animations turned on. They are off by default:
turn them on with `enabled = true` in `[animations]`, and make them faster or
slower with `speed` or `duration_ms`.
[Animations](docs/user-guide.md#animations)

**Tiling that stays out of the way.** New windows split the focused tile
(dwindle). Move focus and windows with the arrow keys, resize them with
**Super+Ctrl+arrow keys**, and maximize or close them from the keyboard.

![Opening, moving and closing tiled terminals](docs/assets/tiling.gif)

**Workspaces on every monitor.** Each monitor has its own ten, switched with
**Super+1…0**. Send the focused window to another workspace with
**Super+Shift+number**. **Super+comma** and **Super+period** move to the
previous or next monitor, and with **Shift** the window comes along.
[Workspaces on several monitors](docs/user-guide.md#workspaces-on-several-monitors)

![Switching workspaces and moving a window between them](docs/assets/workspaces.gif)

**Floating windows when you want them.** **Super+D** floats the focused
window. Hold **Super** and drag to move it, or drag with the right button to
resize it.

![Floating a window and dragging it with Super and the mouse](docs/assets/floating.gif)

**Scrolling columns.** Set `layout = "scrolling"` to lay windows out in an
endless row of columns instead of splitting the screen.

![The scrolling layout moving focus across columns](docs/assets/scrolling.gif)

**Animations, fast and optional.** Windows fade in and out, tiles glide to
their new places, and workspaces slide. They take 180 ms by default, nothing
waits for them, and fullscreen games are never animated. The speed, the curve
and the workspace style are yours to choose, or leave them off.

**Colors from your wallpaper.** Seaside picks a color scheme from the
wallpaper, with readable text and terminal colors, in dark and light versions.
Use it for window borders, include the generated files in foot, kitty or
alacritty, or read it from Minnow, Quickshell and scripts.
[Colors from the wallpaper](docs/user-guide.md#colors-from-the-wallpaper)

**And also:**

- Live configuration: save `~/.config/seaside/config.toml` and changes apply
  at once. A broken file keeps the last good settings and shows an error.
- `seasidectl` for scripting: inspect and move windows and workspaces, list
  outputs, change settings and shortcuts, follow live events, and save window
  screenshots.
- An application launcher (Wofi) on **Super+Space**, and region or whole-monitor
  screenshots on **Super+S** and **Super+Shift+S**.
- What you copy stays pasteable after the app you copied it from closes, and
  an optional clipboard history on **Super+V** is kept in memory only.
- Videos, games and game controllers keep the displays on, also when the app
  does not ask for it.
- Rounded window corners, with borders that follow the curve.
- X11 apps through Xwayland, screen sharing and screenshots through the
  desktop portals, and media keys through PipeWire and MPRIS.
- Low-latency input, tearing for fullscreen games, adaptive sync, night light,
  multiple monitors, a scratchpad, pinned and always-on-top windows, and
  background blur.
- Input from scripts to a window on another workspace, X11 games included,
  while your own keyboard and mouse stay with you.
- Its own cursor set, drawn sharply at every display scale, or any XCursor
  theme you prefer.
- Works with your own Wayland panel, taskbar, workspace buttons, Alt+Tab
  switcher, launcher, notifications, lock screen and idle tools such as
  `swaylock` and `swayidle`, or none at all. Shells such as Minnow and
  Quickshell get window lists, thumbnails and the most recently used order.

![The Wofi launcher over tiled windows](docs/assets/launcher.png)

## Getting started

Start Seaside by typing `seaside` on a text console. **Super** is usually the
Windows key.

| Shortcut | Action |
|---|---|
| Super+Enter | Open a terminal (`foot`) |
| Super+Space | Open the application launcher |
| Super+Q | Close the focused window |
| Super+arrow keys | Move focus |
| Super+Shift+arrow keys | Move the focused window |
| Super+Ctrl+arrow keys | Resize the focused window |
| Super+1…9, 0 | Switch workspace on the focused monitor |
| Super+Shift+1…9, 0 | Move the focused window to a workspace |
| Super+comma / Super+period | Focus the previous / next monitor |
| Super+Shift+comma / period | Move the focused window to the previous / next monitor |
| Super+D | Toggle tiling or floating for the focused window |
| Super+F / Super+Shift+F | Maximize / fullscreen |
| Super+P | Pin the focused window to every workspace |
| Super+\` | Show or hide the scratchpad |
| Super+S / Super+Shift+S | Screenshot a region / the active monitor |
| Super+V | Clipboard history (off until you turn it on) |
| Alt+Tab | Cycle recently used windows |
| Super+drag | Move (left button) or resize (right button) |
| Super+Shift+E | Exit to the console |

Run `seasidectl exit` or press **Super+Shift+E** to return to the console.
If you use a lock screen, start it with `exec seaside` instead, so the console
logs out when Seaside ends. [Lock the screen](docs/user-guide.md#lock-the-screen)
In VirtualBox with 3D acceleration off, start it with
`WLR_RENDERER=pixman seaside`. [All shortcuts](docs/user-guide.md#default-shortcuts) ·
[Starting and exiting](docs/user-guide.md#start-and-exit)

## Configuration

The first start writes a commented `~/.config/seaside/config.toml`. For
example:

```toml
[wallpaper]
path = "/home/you/Pictures/wallpaper.png"

[window]
layout = "dwindle"          # or "scrolling"
gaps_outer = 16
gaps_inner = 8
border_width = 2
corner_radius = 10          # 0 keeps corners square
active_border_color = "colors:accent"  # a color from the wallpaper
titlebars = true

[animations]
enabled = true              # off by default
speed = 1.5                 # higher is faster

[render.blur]
enabled = true

[keybinds]
"Super+B" = "exec firefox"
```

[Configuration guide](docs/user-guide.md#configure-seaside) ·
[Every option, with comments](docs/config.example.toml)

## Documentation

- [User guide](docs/user-guide.md): installing, configuring, `seasidectl`,
  applications and screen sharing, troubleshooting
- [Socket reference](docs/ipc.md): every method and event for scripts, bars and
  AI agents
- [Verification and support](docs/support.md): what is tested, and where
- [Contributing](docs/CONTRIBUTING.md): building, tests, benchmarks and releases
- [Release notes](https://github.com/Zelmari/seaside/releases)

## Building from source

```sh
git clone https://github.com/Zelmari/seaside.git
cd seaside
tools/prepare-xwayland-bridge
meson setup build
meson compile -C build
meson test -C build
```

The [contributor guide](docs/CONTRIBUTING.md#build-and-test) lists the build
dependencies, how to run the tests, and how to build Arch, Fedora and Ubuntu
packages.

## License

Seaside is licensed under the [MIT License](LICENSE). Bundled and third-party
components keep their own licenses.
