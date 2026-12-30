# Use Seaside

Start with the [project README](../README.md) for a short first-session guide
and the [verification and support status](support.md) for the
currently tested environments.

## Install

Seaside runs on x86-64 Arch Linux, CachyOS, Ubuntu 26.04 LTS and Fedora 45.
It needs a normal local login managed by systemd and a graphics driver that
exposes a working hardware cursor plane for your output. The packages pull in
PipeWire audio, the desktop portals, `foot`, Wofi and the other runtime
dependencies. Set up networking before installing; Seaside leaves it to the
operating system.

### Install with one command

Log in on a text console (TTY) as your normal user and type:

```sh
curl -L zelmari.github.io/seaside/i | bash
```

The address serves [`install.sh`](../install.sh), which is also at
`https://raw.githubusercontent.com/Zelmari/seaside/main/install.sh`. Answer
the package manager's questions, or press Enter to accept the defaults. The
installer detects your distribution:

- **Arch Linux and CachyOS:** it trusts the Seaside signing key
  (`B90D 4100 5E21 3581 8C77  D98A E587 B092 6ADC 2DA8`), adds the signed
  `[seaside]` repository to `/etc/pacman.conf`, and installs Seaside with a
  system upgrade. Seaside then updates with the rest of the system through
  `sudo pacman -Syu`.
- **Ubuntu 26.04 LTS and Fedora 45:** it downloads the latest release's
  packages, checks them against the release's `SHA256SUMS`, and installs them
  with `apt` or `dnf`. On Ubuntu this includes the release's `grim` and
  `xdg-desktop-portal-wlr` backports. Run the same command again to update.

Restart your PC once after the first install, or log out and back in. Audio
and screen sharing use services that start when you log in, so they may not
work before that.

Running the installer again is always safe. After an update, save your work,
run `seasidectl exit`, and start `seaside` again to use the new version. Your
configuration in your home directory is kept.

### Install a release by hand

Download `SHA256SUMS` and the files for your distribution from the
[latest release](https://github.com/Zelmari/seaside/releases/latest):

| Distribution | Files |
|---|---|
| Arch Linux, CachyOS | `seaside-VERSION-arch-x86_64.pkg.tar.zst` |
| Fedora 45 | `seaside-VERSION-fedora45-x86_64.rpm` |
| Ubuntu 26.04 LTS | all three files ending in `-ubuntu26.04-x86_64.deb` |

In the download directory, check the files and install them:

```sh
sha256sum --check --strict --ignore-missing SHA256SUMS
# Arch Linux or CachyOS
sudo pacman -U ./seaside-*-arch-x86_64.pkg.tar.zst
# Ubuntu 26.04 LTS
sudo apt install ./*-ubuntu26.04-x86_64.deb
# Fedora 45
sudo dnf install ./seaside-*-fedora45-x86_64.rpm
```

After the first install, restart your PC once so audio and screen sharing work.

### Uninstall

Remove the package with `sudo pacman -R seaside`, `sudo apt remove seaside`
or `sudo dnf remove seaside`. On Arch and CachyOS, also delete the
`[seaside]` block from `/etc/pacman.conf`. Your configuration and state stay
in `~/.config/seaside` and `~/.local/state/seaside` until you delete them.

### Build and install from source

Install Arch's package toolchain, then run the remaining commands in the Git
checkout as your normal user. `pacman -Syu` updates the system before installing
build tools. Use a full Git checkout for development builds so the preparation
script can count its commits. The script stages the selected commit and its
checksummed source archive in a temporary directory. Commit any intended source
changes first so the archive uses the requested revision. `makepkg --syncdeps`
installs declared dependencies as needed and builds the package.

```sh
sudo pacman -Syu --needed base-devel git
git clone https://github.com/Zelmari/seaside.git
cd seaside
staging=$(mktemp -d)
packaging/prepare-source "$staging" "$(git rev-parse HEAD)"
cd "$staging"
makepkg --syncdeps --install
```

Run these commands in order and resolve any failing command before continuing.
`makepkg --packagelist` prints the archive paths, including the separate
debug package when enabled by makepkg. Keep the staging directory for as long as you need the archive or its
build inputs. See the [contributor guide](CONTRIBUTING.md#build-in-a-clean-arch-chroot)
for the isolated build used to qualify candidates.

## Start and exit

Log in on the active Linux virtual console (TTY) and run `seaside` in the
foreground as your normal user. A TTY is the Linux login console reached
through your machine's virtual-terminal keys, typically **Ctrl+Alt+F2** or
another function key. The command uses the logged-in user's runtime directory
and seat. SSH, an existing desktop terminal emulator, and a background job
cannot provide the required foreground console.

In a VirtualBox guest with 3D acceleration disabled, run
`WLR_RENDERER=pixman seaside` from the TTY. Pixman renders the desktop on the
CPU. The virtual display still needs a usable DRM cursor plane.

On Fedora 45's default KMS console, run `kmscon-launch-gui seaside` in the
foreground so kmscon can release the display. In a VirtualBox guest with 3D
acceleration disabled, run `kmscon-launch-gui env WLR_RENDERER=pixman seaside`.

At startup, expect a black desktop with no windows. A panel is optional. Press **Super+Enter** to open `foot`.
In that terminal, run `seasidectl status` to confirm the session is ready or
`seasidectl exit` to return to the same logged-in TTY. If you use a lock screen,
[start Seaside with `exec seaside`](#lock-the-screen) instead. Close or save your work
before ending the desktop session. Seaside checks PipeWire, the user service
manager and portals in the background. The `integrations` field in
`seasidectl status` shows which are checking, available or unavailable.
You can use windows and workspaces while Seaside retries an unavailable service.
The first attempts are a second or two apart, later ones up to a minute.
Configured autostart commands run once when Seaside has claimed its portal
names, when the initial activation fails, or after ten seconds. This gives
applications that request a portal immediately the session’s display and
portal owner. You can launch programs manually as soon as the desktop is ready.
A portal waiting for another service reports `dependency-unavailable` and names
that service.

Seaside publishes `WAYLAND_DISPLAY`, `XDG_CURRENT_DESKTOP`, `XDG_SESSION_TYPE`
and, when X11 is available, `DISPLAY` and `XAUTHORITY` to the systemd user
manager. Arch's dbus-broker launches D-Bus services through this manager, so
applications activated that way receive the session display too. The old values
are restored after exit or a compositor crash for variables whose values still
match Seaside’s when cleanup reads the manager. Removal checks the current
value atomically. Restoring a previously set value uses a separate manager
call, so a concurrent write between the check and that call can be overwritten.
Services activated by classic dbus-daemon’s own launcher require separate
configuration.

The three private portal units stop when their owning compositor exits.
A portal already running under another desktop or left over from an older
Seaside release keeps its name. Seaside keeps running and retries after the
owner releases it.

## Configure Seaside

The first launch creates `~/.config/seaside/config.toml`. If you use an
absolute `$XDG_CONFIG_HOME`, the path is `$XDG_CONFIG_HOME/seaside/config.toml`.
The canonical example explains the settings and their defaults. The package
also installs it at `/usr/share/doc/seaside/config.example.toml`. Change one
existing value, such as `gaps_inner` in `[window]`, and save. A valid live
change applies to the running session. Most settings take effect this way.
The autostart command list takes effect on the next start.
[Canonical TOML](config.example.toml)

If an edit is invalid, Seaside keeps the active settings and displays an error
banner. It reserves space above panels and ordinary windows, and the top outer
gap starts below the reserved work area. A fullscreen output hides its banner
until fullscreen ends. `seasidectl status` reports the config path and error. Correct the
file and save again. A subsequent launch with invalid TOML uses the last
accepted configuration, or built-in defaults when there is no accepted file.
The last-good copy is in `$XDG_STATE_HOME/seaside/last-good-config.toml`,
with `~/.local/state` as the fallback state directory.

Set `[appearance].color_scheme` to `"dark"` or `"light"`. Dark is the default.
Seaside publishes the preference through the Settings portal. Apps that offer
their own appearance setting can override the session preference. Set
`[window].active_border_color` and `inactive_border_color` to quoted
`"#RRGGBB"` hex colors, or to a [color from the wallpaper](#colors-from-the-wallpaper).

### Colors from the wallpaper

Seaside picks a few colors from the wallpaper, works out a readable color
scheme from them, and writes it to files that other apps can read. Nothing else
has to be installed. They change when the wallpaper or `[appearance].color_scheme`
changes, and are worked out once for each wallpaper, away from drawing the screen.

| Name | What it is |
|---|---|
| `background`, `surface`, `surface_variant` | Backgrounds, from the darkest (light: lightest) up |
| `foreground`, `foreground_muted` | Text. `foreground` has a contrast of at least 7:1 on `background`, `foreground_muted` and the accents at least 4.5:1. |
| `accent`, `accent_variant` | The most striking color of the image, and a second one of another hue |
| `on_accent` | Text on `accent` |
| `color0` to `color15` | Terminal colors: black, red, green, yellow, blue, magenta, cyan, white, then the bright ones |
| `accent_100` to `accent_900` | The hue of the accent, from light to dark, the same in both schemes |

Use them for borders with `colors:NAME`:

```toml
[window]
active_border_color = "colors:accent"
inactive_border_color = "colors:surface_variant"
```

The files are in `~/.cache/seaside/colors/`, or `$XDG_CACHE_HOME/seaside/colors/`:

| File | For |
|---|---|
| `colors.json` | Programs, bars and Quickshell. Has the active scheme in `colors`, both schemes in `dark` and `light`, and the main colors of the image in `extracted`. |
| `colors.sh` | Shell scripts: `. ~/.cache/seaside/colors/colors.sh; echo "$accent"` |
| `colors.css` | CSS variables such as `var(--seaside-accent)` |
| `colors-gtk.css` | `@define-color accent ...;` for GTK, Waybar and wofi: `@import url("file:///home/sam/.cache/seaside/colors/colors-gtk.css");` |
| `foot.ini`, `kitty.conf`, `alacritty.toml` | Terminals |

Include the file in your terminal's config:

```ini
# ~/.config/foot/foot.ini
[main]
include=~/.cache/seaside/colors/foot.ini
```

```sh
# ~/.config/kitty/kitty.conf
include ~/.cache/seaside/colors/kitty.conf
```

```toml
# ~/.config/alacritty/alacritty.toml
[general]
import = ["~/.cache/seaside/colors/alacritty.toml"]
```

`foot.ini` has both schemes, and foot 1.22 or newer switches between them with
the color scheme. foot and kitty read the file when they start. kitty can reload open windows with
`kill -SIGUSR1 $(pidof kitty)`, and alacritty reloads by itself.

For any other app, write a template. Seaside fills it in after every change:

```toml
[colors]
templates = [
  { input = "/home/sam/.config/seaside/hyprlock.conf.in", output = "/home/sam/.config/hypr/colors.conf" },
]
```

In the input, `{{accent}}` becomes `#rrggbb`, `{{accent.hex}}` becomes
`rrggbb` and `{{accent.rgb}}` becomes `r, g, b`. `{{dark.accent}}` and
`{{light.accent}}` pick a scheme, and `{{wallpaper}}` is the path of the image.

A shell or a bar can also ask Seaside: `seasidectl colors` prints the same as
`colors.json`, and `seasidectl events colors.changed` reports each change. See
[`query.colors`](ipc.md#querycolors). Minnow can read `colors.sh` with
`minnow.files`, and updates when it changes (see "Colors from the wallpaper" in
Minnow's example configs). Quickshell can read `colors.json` with a `FileView`
that watches it, or follow the `colors.changed` event on the socket.

Set `[colors].enabled = false` to turn this off. `colors:NAME` borders then use
the default border colors.

Set `[window].corner_radius` to round window corners, from 1 to 128 logical
pixels. The default, 0, keeps them square. The window and its border round
together, and the border follows the curve with a smooth edge. Without a border
the edge of the window itself is not smoothed. Fullscreen and maximized windows
stay square. The rounding works with every renderer. It applies to what Seaside
shows on screen; screenshots and screen sharing of a single window keep its
square corners. Menus and other popups of a window are not rounded.

```toml
[window]
corner_radius = 10
```

### Change the pointer

Seaside includes a complete cursor set, also called `Seaside`. The packages
install it as an ordinary theme in `/usr/share/icons/Seaside`, so apps that draw
their own pointer use the same shapes. The compositor draws it without those
files. To use another installed theme or another size, set either value in
`config.toml`, or change it from a terminal:

```toml
[cursor]
theme = "Adwaita"
size = 32
```

```sh
seasidectl settings set cursor.theme Adwaita
seasidectl settings set cursor.size 32
seasidectl settings set cursor.theme auto
```

Both ways apply at once, and the command saves the value in the config. Sizes
are nominal sizes in logical pixels from 8 to 128, and the default is 24.

With `"auto"`, the default for both, Seaside uses the first of these:

1. `XCURSOR_THEME` and `XCURSOR_SIZE` in the environment that starts Seaside,
   for example from `~/.zprofile`.
2. For the theme, your own default in `~/.local/share/icons/default` or
   `~/.icons/default`. Tools such as `nwg-look` write an `index.theme` there.
3. The built-in set at size 24.

The distribution's default in `/usr/share/icons/default` does not replace the
built-in set. If the chosen theme is not installed, Seaside uses the built-in
set. `seasidectl status` shows the theme and size in use, where they came from,
and the reason for a fallback under `cursor`. The log has the same message.

Seaside sets `XCURSOR_THEME` and `XCURSOR_SIZE` for apps started by shortcuts,
autostart, systemd and D-Bus. It also publishes `cursor-theme` and
`cursor-size` through the Settings portal. After a live change:

- The pointer over the desktop changes at once, and so does the pointer in apps
  that ask the compositor for a named shape, such as current releases of
  Firefox, `foot`, and GTK 3 and 4 apps on Wayland.
- Apps that draw their own pointer and follow the Settings portal can update
  while they run.
- Other running apps, including X11 apps, keep their pointer until you restart
  them. The pointer over X11 windows that do not set their own changes at the
  next Seaside start. A shell in an open terminal still passes the old values
  to the apps you start from it.

GTK 3 apps that draw their own pointer can prefer the GNOME setting over the
environment. Set it once with
`gsettings set org.gnome.desktop.interface cursor-theme Seaside`.

The pointer is drawn for each display's scale. Seaside always uses the
hardware cursor plane, which on many graphics cards holds 64 by 64 physical
pixels. A larger pointer is reduced to fit. Animated themes show their
first frame, because a moving pointer image would wake the display for every
frame. The built-in set is not animated.

Under `[input.mouse]`, choose `scroll_direction = "normal"` or `"inverse"`
for wheel and touchpad scrolling. Set `auto_center_on_lock = true` to center
the cursor in the visible content of a focused app when its pointer lock
activates and its input and lock regions include that point. A fullscreen app
can acquire its lock from another output. A windowed app requires the cursor
to be over its content. This policy is off by default and reloads apply from
the next lock acquisition.

A fullscreen app releases its pointer lock when keyboard focus leaves it.
When you return with Alt+Tab, Seaside waits for Alt release before
reactivating an eligible lock request. With centring off, Seaside keeps the
pointer where it is if possible, then tries the saved position and a visible
point in the app's lock region. With centring on, it tries the centre first.
An always-on-top window can cover part or all of the region. The request
stays pending if the region is fully covered.

Under `[render.blur]`, set `enabled = true`
to blur the backdrop behind translucent windows, and
[behind bars and menus](#blur-behind-bars-and-menus) that ask for it. Blur is off
by default. Use `strength` from `0.0` through `1.0` and `passes` from `1` through
`4`.

Set `[audio].default_output` and `default_input` independently. Run
`wpctl status --name` and copy a node name from Sinks or Sources. `"auto"`
lets WirePlumber choose. `seasidectl status` shows the requested and effective
routes and reports configured devices that are temporarily unavailable.

Set `[applications].default_browser` to `"firefox"` or the installed desktop
entry ID of another browser, for example `"chromium.desktop"`. The Firefox
shortcut tries `firefox.desktop`, `org.mozilla.firefox.desktop`, and
`firefox_firefox.desktop` in that order. The entry must handle HTTP and HTTPS
URLs. Seaside also uses it for local HTML and XHTML
when the entry advertises those MIME types. Save the config to switch browsers
for apps in this session. Apps using the desktop portal can still ask you to
choose what opens a link.

Firefox is optional. If the requested browser is unavailable, Seaside restores
any association it still owns to the previous default and reports the effective
handlers under `applications.default_browser` in `seasidectl status`. Seaside
stores the overrides and their fallbacks in `seaside-mimeapps.list` under the
XDG config directory. An external change to a managed association takes
precedence for that browser selection. A different configured browser uses
the newer association as its fallback.

`[applications.open_with]` chooses the application for other local files by
MIME type. Without this table, Firefox opens PDF, SVG, XML and JSON files. A
table in your config is the complete list, and an empty table manages no file
types. To open PDFs in Zathura and SVG images in Firefox, for example:

```toml
[applications.open_with]
"application/pdf" = "org.pwmt.zathura-pdf-poppler.desktop"
"image/svg+xml" = "firefox"
```

Use `"firefox"` or an installed desktop entry ID. The entry must list the type
under `MimeType`; run `gio mime application/pdf` to see the installed choices,
and `gio info -a standard::content-type FILE` for the type of a file. Some
packages, such as Fedora's, leave types that Firefox displays out of its entry.
`"firefox"` still accepts the types in the default table, HTML, PNG, JPEG and
WebM, but its desktop entry ID accepts only the listed ones. Images,
audio, video and plain text keep their usual applications unless you add them.
A `"text/html"` or `"application/xhtml+xml"` entry takes precedence over
`default_browser` for local files. Web links always use `default_browser`.

Unavailable applications, removed entries and external changes to
`seaside-mimeapps.list` are handled per type as described for the browser.
`seasidectl status` shows each type under `applications.open_with`. File
managers and `xdg-mime default` save their choice in the general
`mimeapps.list`, which does not override a type that Seaside manages. Change it
in the Seaside config, or remove its entry there.

If a portal app opens a file that several installed applications support, the
portal can ask you to choose. Your configured application is then listed first.
In Seaside, `xdg-open` identifies files by their content and can take an HTML
fragment or an SVG that starts with a comment for plain text. On Arch, install
`perl-file-mimeinfo` to have it also use the file name.

The Arch package installs `power-profiles-daemon`. Set `[power].profile` to
`"saver"`, `"balanced"`, or `"performance"`. An omitted setting follows the
system policy. Run `powerprofilesctl list` to see supported profiles and
`seasidectl status` to check the requested and effective profile.

Seaside follows chains of symlinks such as a dotfile profile selected by an
intermediate link. On local filesystems that allow Linux read leases on your
config file, it also recognizes pathname truncation and hard-link publication,
and can recover when an inotify queue overflow drops a close notification.

When the filesystem denies leases, for example on a system-owned dotfile,
use a single writer and close it or rename a completed file or profile link
into place. Seaside can confirm those events once it watches the corresponding
inode or directory. If a save finishes before a replacement directory is
watched, or a newly created symlink points to an edited file, save again
after the new path is in place. At startup, a readable managed config works
without a last-good copy. If its contents differ from an existing last-good
copy and the file cannot be leased, Seaside keeps the last-good settings
until it observes a completed save.

### Default shortcuts

| Shortcut | Action |
|---|---|
| Super+Enter | Open `foot` |
| Super+Space | Open the Wofi application launcher |
| Super+S | Drag a rectangle to capture it |
| Super+Shift+S | Capture the active monitor |
| Super+V | Open the [clipboard history](#keep-a-clipboard-history), or offer to turn it on |
| Super+Q | Close the focused window |
| Super+P | Toggle whether the focused window is pinned across workspaces |
| Super+D | Toggle tiling for the focused window |
| Super+F | Maximize the focused window within the configured outer gaps |
| Super+Shift+F | Toggle fullscreen without outer gaps |
| Super+1 through Super+9, Super+0 | Switch to workspaces 1 through 9, then 10, of the focused monitor |
| Super+grave (backtick) | Show or hide the scratchpad on the focused monitor |
| Super+Shift+1 through Super+Shift+9, Super+Shift+0 | Move the focused window to workspaces 1 through 9, then 10, of its monitor, and follow it |
| Super+comma, Super+period | Focus the previous or next monitor, from left to right |
| Super+Shift+comma, Super+Shift+period | Move the focused window to the previous or next monitor, and follow it |
| Super+arrow keys | Focus a window in that direction |
| Super+Shift+arrow keys | Move the focused tile in that direction. Scrolling columns move left or right. |
| Super+Ctrl+arrow keys | Resize the focused window by 32 pixels in that direction. A tile moves its shared edge, and a scrolling column changes width. |
| Alt+Tab | Cycle through recently focused windows on the workspaces currently displayed on all outputs |
| Super+left mouse drag | Move a window |
| Super+right mouse drag | Resize from a side or corner, or move a shared tile boundary |
| Media play/pause, previous, and next | Control one eligible MPRIS player. Seaside prefers a playing player, then the one with the latest playback activity. |
| Media volume down/up and mute | Adjust the default playback device in five-point steps, cap at 100%, or toggle mute |
| Super+Shift+E | Exit Seaside and return to the console |

**Super** is usually the Windows or Meta key. Use `Return` for Enter in a
binding, as shown in the example. The `[keybinds]` table is the
complete active list when present. Removing a line disables that shortcut,
an empty table disables every shortcut, and removing the table restores the
built-in defaults. Add your own app shortcuts with `exec` in the existing
`[keybinds]` table. The generated config includes optional examples you can
uncomment and save.

```toml
"Super+B" = "exec firefox"
```

On keyboards that send media events through Fn or Fn Lock, the printed play
and track controls use the same shortcuts. Plain function keys remain
available to apps and custom bindings. Existing generated stock tables
receive the playback entries once. To add the defaults to a custom table,
copy these lines into its existing `[keybinds]` section. Change a key name
to remap the action or remove its line to disable it.

```toml
"XF86AudioPlay" = "media_play_pause"
"XF86AudioPrev" = "media_previous"
"XF86AudioNext" = "media_next"
```

Run `seasidectl bindings` to see the shortcuts the running session is using.
[Binding examples and action names](config.example.toml)

The default pointer is a black arrow with a white outline from Seaside's own
cursor set. [Change the pointer](#change-the-pointer) explains how to use
another theme or size. Apps can request their own pointer shapes. Tiled,
floating, and maximized windows use
`window.border_width`. A brighter border marks the focused window, and
fullscreen windows are borderless. Focusing a tile puts the workspace's
tiles above ordinary floating windows and reveals the selected tile over a
covering maximized window. Focusing a floating window raises it and its dialogs.
To move or resize a floating
window, drag its title bar or resize handles where the app provides them.
Set `allow_edge_drag = true` in `[window]` to move floating windows partly
past the edge and drop windows onto the other monitor's visible workspace.

New windows that cannot change size, because their smallest and largest size
are the same, open floating at their own size, centered on their monitor. Such
windows are often dialogs, splash screens or small tools. Press Super+D to put
one into a tile, and again to float it. A window keeps its place when it
changes its size limits later, so it never leaves or enters a tile on its own.
A window that would not fit on its monitor opens in a tile as before.
Set `float_fixed_size = false` in `[window]` to tile these windows too, or run
`seasidectl settings set window.float_fixed_size false`. The change applies to
open windows at once, except those you moved in or out of a tile by hand.

During a resize, Seaside can briefly scale the app's last drawn frame to keep
the window aligned with the pointer while the app redraws.

Use `seasidectl window toggle-always-on-top [ID]` or bind
`toggle_window_always_on_top` to keep a window and its dialogs over other
windows, including fullscreen and maximized apps. Supplying an ID leaves
keyboard focus where it is. Pin the same window to show it on other numbered
workspaces on its monitor. Always-on-top applies when its workspace is visible,
including when the scratchpad is open.

Set `titlebars = false` in the existing `[window]` table to hide app-drawn
title bars in Foot and other Wayland apps that support decoration negotiation.
The setting updates open windows when you save the file. Set it to `true`
to restore app-drawn title bars. Seaside's focus border is controlled by
`border_width`. Apps that draw a header as part of their content can keep it.

### Paste after closing the app

What you copy stays pasteable after you close the app you copied it from, as
long as you have not copied something else since. On plain Wayland and X11, the
copy goes away with its app. Seaside instead takes its own copy of the text,
one image (PNG if the app offers it) and copied files each time you copy, and
offers that once the app is gone. It does this for Wayland and X11 apps alike.

The copy stays in memory only. Seaside leaves out copies that a password manager
marks as private, as KeePassXC does, and an app that clears the clipboard
clears it for good. A copy larger than `persist_max_mb` in total keeps only the
types that fit.

```toml
[clipboard]
persist = true          # Keep the clipboard (default)
persist_primary = false # Also keep the middle-click selection
persist_max_mb = 16     # Most a single copy may hold, from 1 to 1024
```

The primary selection, the text you select and paste with the middle mouse
button, changes every time you select something. It is not kept by default.

### Keep a clipboard history

Clipboard history is off by default. Press Super+V and choose **Turn on
clipboard history**, or set it in the config:

```toml
[clipboard]
history = true
```

Super+V then lists the texts you copied, newest first. Type to search, press
Enter to copy an entry again, and paste as usual. Escape or Super+V closes the
list.

**The list shows everything you copy in plain text, including passwords.**
Seaside leaves out copies that a password manager marks as private, as KeePassXC
does. It cannot recognise other passwords, and any app running as your user
can read the history.

The history holds the last 50 texts of up to 1 MiB each, from Wayland and X11
apps. It leaves out images. It stays in memory and is not written to a file on
disk. Turning it off or exiting Seaside deletes it. To empty the history and
the clipboard yourself, run `seaside-clipboard clear` or uncomment its
Super+Shift+V example in `[keybinds]`.

If you already have a config with a `[keybinds]` table, add the shortcut to it:

```toml
"Super+V" = "exec seaside-clipboard pick"
"Super+comma" = "focus_monitor previous"
"Super+period" = "focus_monitor next"
"Super+Shift+comma" = "move_to_monitor previous"
"Super+Shift+period" = "move_to_monitor next"
```

### Workspaces on several monitors

Every monitor has its own workspaces 1 to 10. Super+1 through Super+0 switch
among those of the focused monitor, and Super+Shift+1 through Super+Shift+0
move a window between them. With one monitor, that is all there is.

To work on another monitor, focus it with Super+comma or Super+period, or click
it. `focus_monitor` and `move_to_monitor` take `left`, `right`, `up` or
`down` for the monitor in that direction, or `next` and `previous` to go
through them from left to right and wrap around. For example:

```toml
"Super+Ctrl+Alt+Left" = "focus_monitor left"
"Super+Ctrl+Alt+Shift+Left" = "move_to_monitor left"
```

`move_to_monitor` puts the window on the workspace the other monitor shows.

When you unplug a monitor, its windows wait on the workspaces with the same
numbers of the primary monitor: a window from workspace 3 goes to workspace 3
there. When the monitor comes back, it shows the workspace it showed before and
gets its windows back, except those you moved yourself in the meantime. A
different monitor starts with ten empty workspaces of its own.

### Scratchpad

Press **Super+grave** to show the scratchpad on the focused monitor and focus
it. You can launch apps there and arrange them with the same layout controls
used on numbered workspaces. Press the shortcut again to restore the numbered
workspace and its previous focus. If the scratchpad is open on the other
monitor, the shortcut moves it to the focused one. If you close the scratchpad
while the other monitor has keyboard focus, that monitor keeps focus.
Selecting a numbered workspace on the monitor that shows it also hides the
scratchpad, and so does unplugging that monitor.

Use `seasidectl window to-scratchpad` to move the focused window and its
dialogs into the scratchpad, or bind `move_to_scratchpad` to a shortcut.
Use the regular numbered move shortcut to bring them back. Moving a pinned
window into the scratchpad unpins it. Hidden scratchpad windows stay open
and are excluded from Alt+Tab.

Use `seasidectl scratchpad toggle` to toggle it from a script. The
`seasidectl workspaces` result describes it in the `scratchpad` field.
An IPC row that refers to the scratchpad uses `workspace_name: "scratchpad"`
and a null `workspace_id`.

### Monitors and layouts

Use `seasidectl outputs` to find the identity or connector selector reported
for each display. Use that value in a `[[monitors.output]]` override to set
mode, scale, rotation or position for one monitor. The example shows how to
write an override. Seaside selects the closest advertised refresh at the
requested resolution within 0.5 Hz. For example, 60 Hz can select 59.951 Hz.

Set `left_to_right = ["connector:HDMI-A-1", "connector:DP-1"]` in
`[monitors]` to put HDMI-A-1 on the left. The list affects placement and the
order of `focus_monitor next`, while `primary` controls where the windows of
an unplugged monitor wait. Seaside skips absent displays and appends unlisted displays in
its usual automatic order. Each selector must identify at most one active
display, and each display can appear only once. Use `position = "auto"`
for all active displays with `left_to_right`. Saving the file applies a valid
new order without restarting the session.

Each monitor has its own workspaces 1–10, as described in
[Workspaces on several monitors](#workspaces-on-several-monitors). A third
connected monitor stays disabled until a slot opens. The pointer crosses anywhere along a side-by-side edge at the
matching percentage of the other monitor's height.

The `power_state` field shows whether the monitor is awake, asleep, or
disabled. Sleeping monitors keep their workspaces. Keyboard or pointer
activity wakes them together. Both displays share the same idle deadline,
which defaults to 15 minutes. A visible fullscreen app, a client idle
inhibitor, a playing video or a game keeps both awake; see
[Videos and games](#videos-and-games-keep-the-displays-on). Dwindle
splits space around a window as new windows open. Scrolling places windows in
horizontal columns. Set `layout = "scrolling"` in `[window]` to switch the
layout. [Monitor settings](config.example.toml)

### Videos and games keep the displays on

The displays stay on, and programs such as `swayidle` are held back, while
any of these is true. None of them count while the screen is locked, and
the idle time starts again when the last one stops.

- **A visible fullscreen window.**
- **A visible app that asks to stay awake** through the Wayland idle inhibit
  protocol, as `mpv` does while it plays.
- **An app that asks through D-Bus.** Firefox while it plays a video, VLC,
  SDL games and Flatpak apps ask `org.freedesktop.ScreenSaver` or the Inhibit
  portal, which Seaside answers itself. This works for a video in a window that
  is not fullscreen too. Turn it off with `app_inhibitors = false` in `[idle]`.
- **A playing media player with a visible window.** Seaside follows MPRIS
  players, the ones media keys control, and keeps the displays on while one
  reports that it plays and a window of the same process is shown on a
  monitor. Music from a player on a hidden workspace does not count. Turn it
  off with `media_keeps_awake = false`. Apps that run through Xwayland share
  the bridge's process, so this does not see their windows; they usually ask
  through D-Bus instead.
- **A game.** A floating window that covers a whole monitor, as borderless
  games use, or a window whose app ID matches a pattern in `game_app_ids`.
  The default list matches Steam games (`steam_app_*`, also games run through
  Proton) and `gamescope`. Add your own, for example
  `game_app_ids = ["steam_app_*", "gamescope", "Minecraft*"]`. Run
  `seasidectl windows` to see app IDs. Turn it off with
  `games_keep_awake = false`.

Game controllers send their input to the game, not to Seaside. So Seaside
also reads the controllers you can use, without taking them from the game, and
counts their buttons, d-pad and large stick movements as activity. Small stick
drift and motion sensors do not count. Turn it off with
`gamepad_activity = false`.

### Tearing in fullscreen games

Tearing shows each new frame as soon as it is ready instead of waiting for
the display's next refresh. Seaside only tears a fullscreen window with
nothing drawn above it. Set `tearing` in `[render]` to choose when:

- `"client"`, the default, tears when the app asks. Vulkan games ask when
  their own vsync is off. OpenGL games through Xwayland never ask.
- `"always"` also tears apps that do not ask. An app that marks its content
  as video or photo stays synchronized. Browsers usually do not mark
  fullscreen video, and X11 apps cannot because the Xwayland bridge does not
  forward the content type, so such video tears in this mode. Switch with
  `seasidectl tearing client` while watching, or turn on adaptive sync. A
  game paced by the display runs uncapped, so set a frame limit in the game
  if you want one.
- `"off"` keeps every frame synchronized.

The older `allow_tearing = true` means `"client"` and `false` means `"off"`.
If both keys are set, `tearing` wins and the session log notes the conflict.
Run `seasidectl tearing off`, `client` or `always` to switch modes while a
game runs. `seasidectl tearing toggle` swaps `client` and `always`; from
`off` it returns to the mode last used in this session, or `client`. The
change is saved to the configuration and applies from the next frame. In `seasidectl tearing status` and `seasidectl outputs`, the `tearing`
entry's `source` shows whether applied tearing was asked for (`client`) or
`forced`.

### Popups over fullscreen apps

A fullscreen app hides the bars and popups on its display. To see volume and
notification popups in games and films, run this, or set
`overlays_over_fullscreen = true` in `[render]`:

```sh
seasidectl settings set render.overlays_over_fullscreen true
```

The change applies at once, even to a popup that is already open. It also
covers notifications of X11 apps such as Steam. Popups of a fullscreen X11 app
itself always show.

- **Which popups show.** Only those on the layer called `overlay`. Bars
  normally use `top`, so they stay hidden. If your notifications do not show,
  look for a layer setting in the program that draws them. For Mako it is
  `layer=overlay`.
- **What it costs.** Nothing while no popup is open. While one is open, tearing
  and direct scanout pause on that display, so a game can respond a little
  slower. Both return when the popup closes. A program that keeps an empty,
  transparent overlay open pauses them the whole time.
- **Keyboard and mouse.** The app keeps the keyboard. You can click a popup, but
  while a game holds the mouse pointer, clicks still go to the game.

A launcher or menu that asks for the keyboard shows with either setting.

### Animations

Seaside can animate windows, in the style of Hyprland and niri. Animations are
off by default. Turn them on in your config:

```toml
[animations]
enabled = true
```

- **What animates.** Windows fade and zoom in slightly when they open and out
  when they close. Tiles glide to their new places when the layout changes, the
  scrolling layout scrolls smoothly, and maximize, fullscreen and keyboard moves
  or resizes of floating windows move smoothly too. Switching workspaces slides
  the old one out and the new one in on that monitor.
- **Speed.** `duration_ms` (180 by default) sets how long each animation takes,
  and `speed` divides every duration, so `speed = 2.0` is twice as fast. Set
  `window_ms`, `layout_ms` or `workspace_ms` for one kind only; 0 turns that kind
  off. `curve` is `"ease-out-cubic"` (default), `"ease-out-quint"`,
  `"ease-out-expo"` for the snappiest start, or `"linear"`.
- **Workspace style.** `workspace = "slide"` (default) slides sideways,
  `"slide-vertical"` up and down, and `"fade"` cross-fades.
- **Nothing waits for it.** Focus, the layout and the pointer change at once.
  A click lands where the window is going, not where it is drawn. A new change
  starts from what is on screen, so animations never jump.
- **What does not animate.** Dragging with the pointer, fullscreen games (they
  ask for tearing or mark their content as a game), and the lock screen.
- **What it costs.** Only while something moves. Seaside scales the window's
  last frame during the animation instead of asking the app to redraw at every
  size, and draws nothing extra when idle or with animations off.

Saving the file applies changes at once. [Animation settings](config.example.toml)

## Control the session

Run `seasidectl` in `foot` or another terminal launched inside the running
session. That process inherits the session's socket information. The client
prints a JSON response. An error response includes a code and message.

| Command | What it does |
|---|---|
| `seasidectl status` | Check readiness, active layout and tiling, and the last error |
| `seasidectl version` | Show the running Seaside's version and the IPC methods and events it supports |
| `seasidectl bindings` | List active shortcuts and actions from the current configuration |
| `seasidectl outputs` | List displays, selectors, modes, power state, and capabilities |
| `seasidectl outputs --focused-connector` | Print only the active monitor's connector name, such as `DP-1`, for scripts |
| `seasidectl workspaces` / `seasidectl windows` | Inspect workspace and window IDs and state |
| `seasidectl window icon ID` | Read an app-supplied icon name or base64 PNG bitmap |
| `seasidectl window screenshot ID --output FILE` | Save a mapped window as a PNG using its ID |
| `seasidectl focus` | Inspect the focused output, workspace, and window |
| `seasidectl workspace 2` | Show workspace 2 of the focused monitor. Add `--monitor out-2` for another monitor's. |
| `seasidectl monitor focus out-2` | Focus monitor `out-2`. `seasidectl outputs` lists the IDs. |
| `seasidectl window to-monitor out-2` | Move the focused window to what monitor `out-2` shows, and follow it |
| `seasidectl window focus 42` | Focus window 42, first showing its workspace or the scratchpad if hidden |
| `seasidectl window to-workspace 2` | Move the focused window to workspace 2 and follow it |
| `seasidectl window move-background 42 --workspace 2` | Move window 42 and its dialog family between hidden workspaces |
| `seasidectl launch --workspace 2 -- foot` | Place a standalone Wayland app on hidden workspace 2 |
| `seasidectl window toggle-fullscreen` | Toggle fullscreen on the focused window |
| `seasidectl window toggle-always-on-top [ID]` | Toggle always-on-top for the focused window or the specified window ID |
| `seasidectl night-light status` | Show the requested night light and the display's applied state |
| `seasidectl night-light on` | Enable night light and save the preference |
| `seasidectl adaptive-sync status` | Show the adaptive-sync mode and, per display, whether it is requested, applied or still pending |
| `seasidectl adaptive-sync toggle` | Switch adaptive sync between `off` and the last mode other than `off` used in this session, including the one it started with, or `fullscreen` if there was none, and save it. `off`, `fullscreen` and `always` set a mode directly. The change applies on the display's next frame. |
| `seasidectl tearing status` | Show the tearing mode and each display's tearing state |
| `seasidectl tearing always` | Set the tearing mode to `off`, `client` or `always` and save it |
| `seasidectl tearing toggle` | Swap `client` and `always`, or leave `off` for the last mode used |
| `seasidectl settings` | Read editable values and the settings revision |
| `seasidectl settings set power.profile balanced` | Save and apply a power profile. Use `system` to follow system policy. |
| `seasidectl settings set cursor.theme Adwaita` | Save and apply a pointer theme. Use `cursor.size` for the size and `auto` to follow the environment. |
| `seasidectl settings set clipboard.history true` | Turn the clipboard history on or off and save it |
| `seasidectl settings set window.float_fixed_size false` | Tile or float new windows that cannot change size, and save it |
| `seasidectl settings set render.overlays_over_fullscreen true` | Show or hide [popups over fullscreen apps](#popups-over-fullscreen-apps) and save it |
| `seasidectl settings set idle.display_off_after_minutes 15` | Set the shared display idle timeout |
| `seasidectl keybind set Super+N 'night_light toggle'` | Save and apply a shortcut. Use `keybind unset CHORD` to remove it or `keybind reset` for defaults. |
| `seasidectl debug render` | Show rendering, presentation, and trace status |
| `seasidectl events` | Print live events until interrupted with Ctrl+C |
| `seasidectl events window.focused workspace.changed` | Print only the events you name |
| `seasidectl exit` | End the session and return to the console |
| `seasidectl --help` | List the available CLI forms |

Both `seaside --version` and `seasidectl --version` report the build version
and source revision. These commands also work outside a Seaside session.

Scripts, bars and AI agents can use the local socket behind `seasidectl`
directly. The [socket reference](ipc.md) describes how to connect, every method
and every event, with examples.

Each `query.windows` row includes the app-supplied `icon_name` and a
`has_icon_bitmap` flag. Send `query.window_icon` with the `window_id` to get
the window's icon name and `png_base64`. Use the named icon from your theme
when available and the PNG as a fallback.

Use the ID from `seasidectl windows` to capture a specific window, including
one on a hidden workspace. A dialog with its own ID can be captured
individually. The command leaves focus, pointer, and clipboard alone. On
success its JSON result includes `window_id`, `output`, the PNG dimensions
`width` and `height`, and the captured rectangle in root-surface logical
units as `surface_x`, `surface_y`, `surface_width`, and `surface_height`.
To map the centre of pixel `(x, y)` to the root surface, use
`surface_x + (x + 0.5) * surface_width / width` and
`surface_y + (y + 0.5) * surface_height / height`. The `frame_id` changes
when the capture geometry changes or the window remaps. If the window closes
or the geometry changes during capture, the command reports failure and
leaves the destination file alone.

### Background input

Open one persistent connection to the local JSONL socket at
`$XDG_RUNTIME_DIR/seaside/$WAYLAND_DISPLAY.sock` to automate a hidden
window, whether it is a native Wayland or an X11 one. The connection gets a
private keyboard and pointer that only the selected app can use. Your own
keyboard, pointer, focus and clipboard stay as they are. Select the window by ID
and wait for its app to get both devices. A Wayland client may only have one
automation seat at a time, and only one X11 window can be automated at a time.

The [socket reference](ipc.md#automation) lists the methods with their parameters
and errors. In short: call `automation.open`, wait until `automation.status`
reports `ready`, then send `automation.click`, `automation.key` and the others.

Pass the frame geometry ID and convert PNG pixels to root-surface logical
coordinates using the screenshot metadata above. Every input method accepts an
optional `window_id` from the same dialog family. Capture the dialog itself
when addressing it by ID. Mouse buttons and keycodes use Linux evdev numbers,
such as `272` for the left mouse button and `30` for A. Scroll `axis` is
`vertical` or `horizontal` and `steps` is a signed number of wheel steps.
For example, send an atomic click using the frame ID returned by your capture.

```json
{"v":1,"id":3,"method":"automation.click","params":{"frame_id":27,"x":18.5,"y":42.5,"button":272}}
```

A game that captures the pointer to turn its camera needs a distance rather than
a position. Set `relative` to `true` and `x` and `y` are how far to move, in
logical units and without a limit at the edges of the window. Each may be at most
100000 in either direction.

```json
{"v":1,"id":4,"method":"automation.move","params":{"frame_id":27,"x":120,"y":-15,"relative":true}}
```

Input pauses when the family is visible or the physical keyboard or pointer
focuses another window on the same Wayland connection or of the same X11 app.
The seat releases held keys and buttons when paused, cancelled, disconnected, or
when a target is lost. Poll `automation.status` through `awaiting_devices`
to `ready`. A client that cannot bind both devices reports `unsupported_client`.
Capture again after a `stale_frame` error.

If an app does not keep up with its input, Seaside holds the reply until it does,
so wait for each reply before you send more. After two seconds the call fails with
`busy` and has no effect.

An app may ignore a click that arrives together with the focus. Send an
`automation.move` first if the first click has no effect.

#### X11 windows

An X11 app sees its window as focused from the first input until automation
pauses or ends. These limits come from sharing one X server:

- Input also pauses while a focused X11 window captures the pointer, such as a
  second game. X11 reports the raw motion of every mouse to every app that asks
  for it, so the two could not be kept apart.
- While input is being sent, X11 apps that read raw mouse motion do not see
  yours. Ordinary pointer events are not affected.
- X11 apps that listen to all keys or buttons, such as global hotkey tools, also
  see the private ones.
- A target that hides the pointer with `XFixesHideCursor` hides yours over X11
  windows too. GLFW and SDL do not do this.
- An X11 app may draw a hidden window only about once a second, and react to
  input as slowly, if it waits for the display.
- Windows games on Wine or Proton take keys only while no other X11 window has
  your focus. Clicks still arrive. While automation is open, such a game believes
  it is active and may run at full speed.
- The title bar that Seaside adds to an X11 window takes no background input.
- If you bring a game into view while automation has its pointer captured, the
  game may move your pointer to where it wants it when it lets go.

Headless Wayland probes received clicks and keys in Qt 6.12.1 and Foot 1.28.0.
The SDL 3.4.20 probe received keys and required
`SDL_MOUSE_FOCUS_CLICKTHROUGH=1` for a click immediately after keyboard entry.
The GTK 3.24.52 and 4.24.2 probes left the additional seat unbound after mapping
and returned `unsupported_client`.
[SDL Wayland input handling](https://github.com/libsdl-org/SDL/blob/release-3.4.20/src/video/wayland/SDL_waylandevents.c#L926-L934)

X11 test clients received clicks, scrolling, held keys and relative motion in
GLFW 3.5.1, SDL 3.4.22 and SDL 2 (sdl2-compat 2.32.76) with Xwayland 26.1.0,
with the pointer free and captured. In GTK 3.24.52 on X11, typing, a button, a
menu and a dialog worked at scales 1, 1.5 and 2. SDL ignores a click within
10 ms of the focus. Minecraft itself was not tested. The Xwayland server must
give every seat its own devices, otherwise X11 windows report
`unsupported_client`.

Shells such as Quickshell and Minnow can read and change settings over the same
local socket. Changes take effect live and are saved to the user configuration
file. See [`query.settings`](ipc.md#querysettings),
[`action.settings_update`](ipc.md#actionsettings_update) and the
[`settings.changed`](ipc.md#settingschanged) event.

`launch --workspace` executes a standalone Wayland command with a dedicated
connection and a private runtime directory. Use a command that opens a new
native Wayland instance. Session D-Bus activation, X11, layer-shell, the
[window list](#taskbars-and-docks), and privileged clipboard control are
unavailable to that client. Ordinary clipboard requests require a serial from
the app’s seat. Apps with their own instance-reuse mechanism need their
app-specific isolated-instance options.
Launch `foot` directly for a fresh terminal. `footclient` requires an existing
server and can try a shared socket, so Seaside rejects it for scoped launches.
The command returns the first mapped `window_id`. If the app closes its
connection or maps no window within eight seconds, the command returns
`unsupported_launch`. Use trusted commands, which retain their usual access
to files and services under your account.

Both workspace commands check visibility on every display. `move-background`
requires two hidden workspaces and an unpinned family. New windows, dialogs,
and remaps from a scoped launch require a hidden workspace at map time. You
can show an existing mapped window yourself by selecting its workspace.

A script can follow windows as they open, change and close. The
[events](ipc.md#events) in the socket reference report each change.

A window's `attention` becomes true when an app asks for attention while another
window or a panel has the keyboard. It clears when the window gets keyboard focus
or is unmapped.

Shells can use the `action.window_focus` method with a `window_id` to focus any
mapped window. It also takes the keyboard back from a panel, unless that panel
asked for exclusive keyboard use.

## Use applications and sharing

- **Wayland and X11 apps.** Open Wofi with Super+Space or run the app in a
  Seaside terminal. The first X11 client starts Seaside’s packaged copy of
  `xwayland-satellite` on demand.
  If that service exits, a subsequent X11 connection can start it again.
- **X11 popups.** Menus and tooltips of X11 apps open next to their window. A
  popup that belongs to no window, such as a Steam notification, appears where
  the app puts it, above all windows. It takes no tile and no keyboard focus,
  and a click goes to the app. Under a fullscreen app it stays hidden, like
  other [popups over fullscreen apps](#popups-over-fullscreen-apps). It may
  cover at most half of its monitor, so that no app can hide the desktop behind
  it: a larger one opens as an ordinary window, and one that grows larger stays
  hidden until it is smaller again. Such a
  popup gets keys only while an X11 window has the keyboard, so an X11 launcher
  like dmenu cannot be typed into while a Wayland window is active.
  Popups of [sandboxed apps](#sandboxed-apps) never show above all windows:
  they open as ordinary windows, because sandboxed apps cannot add overlays.
- **Input methods.** Native Wayland apps can compose text through a Wayland
  input method running in your session. Seaside accepts one input method per
  seat and withholds surrounding text in password, PIN, and sensitive fields.
- **Clipboard.** Local Wayland clients running as your user, except
  [sandboxed apps](#sandboxed-apps), can read and replace clipboard and primary
  selections in the background. Use `wl-copy` and
  `wl-paste` for command-line transfers. Seaside keeps a copy
  [after its app closes](#paste-after-closing-the-app) and can
  [keep a history](#keep-a-clipboard-history). A background X11 app can also
  exchange either selection with a Wayland app while your current window keeps
  keyboard focus. For example, text copied with `xclip -selection clipboard`
  is available to `wl-paste`. Seaside’s bridge includes the upstream
  data-control change for this purpose.
  [Upstream implementation](https://github.com/Supreeeme/xwayland-satellite/pull/431)
- **Audio.** The media keys adjust the current default playback device through
  WirePlumber. Run `wpctl status` to list devices and
  `wpctl get-volume @DEFAULT_AUDIO_SINK@` to inspect the current volume and
  mute state. Physical Fn mappings depend on which events the keyboard emits.
- **Screen sharing.** Use the application's desktop-portal sharing option.
  Choose a monitor or a window in the external picker and then confirm in
  your app if prompted. The chosen window stays selected while it moves or its
  workspace is hidden. Closing the source ends its stream. The package's
  default chooser is a Wofi overlay that leaves the tiling layout in place.
  Its command is configured in `/etc/xdg/xdg-desktop-portal-wlr/Seaside`.
  The portal uses your per-user chooser config if you supply one. Isolated
  audio from one selected application is deferred. Receiving apps handle
  desktop audio and microphone selection.
- **Screenshots.** Both screenshot shortcuts save a PNG in
  `~/Pictures/Screenshots/` and copy it to the clipboard. Press Escape to
  cancel region selection. Super+Shift+S captures the active monitor, which is
  the one with keyboard focus. Clicking a window or the desktop on a monitor or
  selecting one of its workspaces makes it active. Moving the pointer across
  does not. To capture every monitor in one picture, run
  `seaside-screenshot all` or bind `"exec seaside-screenshot all"` to a
  shortcut. If your config already has a `[keybinds]` table,
  copy the screenshot bindings from the [example config](config.example.toml).
- **Panels.** External panels that use Wayland layer-shell can
  run alongside Seaside. Ordinary layers hide while an app is fullscreen on
  that display and return afterward. You can
  [keep popups visible](#popups-over-fullscreen-apps). A panel can also
  [list and control windows](#taskbars-and-docks),
  [show the workspaces](#workspace-buttons) and
  [blur what is behind it](#blur-behind-bars-and-menus).

[Verified app and hardware coverage](support.md#tested-environments)

### Taskbars and docks

Taskbars and docks that use the wlroots window list protocol
(`zwlr_foreign_toplevel_management_v1`) work in Seaside. For example, add
Waybar's taskbar to `~/.config/waybar/config.jsonc`:

```jsonc
{
  "modules-left": ["wlr/taskbar"],
  "wlr/taskbar": {
    "on-click": "activate",
    "on-click-middle": "close",
    "on-click-right": "fullscreen"
  }
}
```

- **What they see.** The title, app ID, monitor and parent window of every
  mapped window, and whether it is active, maximized or fullscreen. A window on
  a hidden workspace belongs to the monitor that owns the workspace, and a
  scratchpad window to the monitor that shows the scratchpad, or else the
  focused one. Waybar shows only the windows of its
  own monitor unless you set `"all-outputs": true`.
- **What they can do.** Focus or close a window, and turn maximize and
  fullscreen on or off. Focusing works like `seasidectl window focus`: it shows
  the window's workspace or the scratchpad first if hidden. Seaside has no
  minimized state and ignores minimize requests.
- **Workspaces.** The protocol does not say which workspace a window is on. Use
  `seasidectl windows` or [`query.windows`](ipc.md#querywindows) for that.
- **Who can use it.** Any program running as your user, except
  [sandboxed apps](#sandboxed-apps) and apps started with
  `seasidectl launch --workspace`.

### Workspace buttons

Bars that use the standard workspace protocol (`ext_workspace_v1`) work in
Seaside. For example, add Waybar's workspace buttons to
`~/.config/waybar/config.jsonc`:

```jsonc
{
  "modules-left": ["ext/workspaces"],
  "ext/workspaces": {
    "sort-by-id": true,
    "on-click": "activate"
  }
}
```

- **What they see.** One group for each monitor with its workspaces 1 to 10,
  which are shown right now, and which have a window that asked for attention.
  Waybar shows only the workspaces of its own monitor unless you set
  `"all-outputs": true`. An unplugged monitor's workspaces go away with it.
- **What they can do.** Switch to a workspace, like
  `seasidectl workspace N --monitor OUTPUT_ID`. The ten workspaces are fixed,
  so bars cannot add, remove or move them.
- **Not included.** The scratchpad, and which workspaces have windows. Use
  `seasidectl workspaces` and `seasidectl windows` for those. While the scratchpad
  is open, no workspace of the monitor that shows it counts as shown.
- **Who can use it.** The same programs as the
  [window list](#taskbars-and-docks).

### Alt+Tab in a shell

A shell such as Minnow or Quickshell can draw its own window switcher. Bind
Alt+Tab to a command of the shell instead of `cycle_focus_mru`, for Minnow:

```toml
"Alt+Tab" = "exec minnowctl call switcher"
"Alt+Shift+Tab" = "exec minnowctl call switcher-back"
```

The shell decides what `switcher` and `switcher-back` do.

- **Which windows, in which order.** [`query.windows`](ipc.md#querywindows)
  lists every window with its workspace and monitor. Sort by `last_focused`,
  highest first, to put the window you used last first. After that, a
  [`window.focused`](ipc.md#windowfocused) event makes its window the most
  recent one.
- **Pictures.** Each row has an `identifier`, the window's ID in
  `ext_foreign_toplevel_list_v1`. Capture it with
  `ext_foreign_toplevel_image_capture_source_manager_v1` and
  `ext_image_copy_capture_manager_v1`. This works for windows on hidden
  workspaces too.
- **Hold Alt, press Tab.** Open the switcher as a layer surface that takes the
  keyboard. Seaside still runs the binding each time Tab is pressed while Alt is
  held, so make the command move to the next window when the switcher is
  already open. The switcher gets the release of Alt: focus the chosen window
  then, with `action.window_focus` or the window list protocol. Alt may already
  be up when the switcher gets the keyboard, so check the modifiers it gets
  with the keyboard too.

### Blur behind bars and menus

A see-through bar, menu or window can ask Seaside to blur what is behind it
through the standard background effect protocol (`ext_background_effect_v1`).
Turn blur on in your config first:

```toml
[render.blur]
enabled = true
```

If you write a bar:

- **Ask for the parts you want.** Call `set_blur_region` with the shape of your
  bar, for example without its rounded corners, and commit the surface. Seaside
  blurs exactly that shape, cut to the size of the surface. It works for layer
  surfaces, menus, windows and their subsurfaces.
- **Draw it see-through.** The blur is behind your surface, so it shows only
  where your pixels are not opaque.
- **Watch `capabilities`.** It contains `blur` while blur works, and Seaside
  sends it again when the config changes. Use a more opaque color without it, so
  that text stays readable. Your region is remembered in the meantime.
- **Keep the shape simple.** Seaside draws every rectangle of the region
  separately and ignores a region of more than 4096.
- **Windows** that set no region get blur wherever they are see-through. Set an
  empty region if you want none.
- **Who can use it.** The same programs as the
  [window list](#taskbars-and-docks). Seaside offers the protocol only when it
  draws with OpenGL ES, which it does with a working graphics driver.

A blurred bar costs some graphics time whenever something behind it changes, and
nothing otherwise. Fullscreen apps are not affected, because Seaside hides bars
over them. Popups that you
[keep visible there](#popups-over-fullscreen-apps) can be blurred too, and cost
that time while they are open.

The terminal `foot` asks for blur too if you set `blur=yes` and an `alpha` below 1
in its colors.

### Dimming and other idle actions

Programs that act when you are away, such as `swayidle`, work in Seaside through
the standard idle protocol (`ext_idle_notify_v1`). For example, this dims a
laptop screen after five minutes and restores it when you return:

```sh
swayidle -w timeout 300 'brightnessctl --save set 10%' resume 'brightnessctl --restore'
```

- **What counts as activity.** Keys, clicks, scrolling and pointer movement from
  your own keyboard and mouse, game controller input, an app that calls
  `SimulateUserActivity` on `org.freedesktop.ScreenSaver`, and returning from
  another virtual terminal.
- **What holds it back.** The same things that keep the displays on, see
  [Videos and games](#videos-and-games-keep-the-displays-on). The time starts
  again when they stop. Nothing holds it back while you are on another virtual
  terminal.
- **Display sleep is separate.** Seaside turns the displays off by itself after
  `display_off_after_minutes` in `[idle]`, so `swayidle` does not need to.
- **Who can use it.** The same programs as the
  [window list](#taskbars-and-docks).

### Lock the screen

Lock screens that use the standard lock protocol (`ext_session_lock_v1`) work in
Seaside. `swaylock` is one. Install it, then add a shortcut to
`~/.config/seaside/config.toml`:

```toml
[keybinds]
"Super+Escape" = "exec swaylock -f"
```

To lock after five minutes and before the computer goes to sleep, run
`swayidle`, for example as an autostart command:

```toml
[autostart]
commands = ["swayidle -w timeout 300 'swaylock -f' before-sleep 'swaylock -f'"]
```

Keep both options. With `-f`, `swaylock` returns once every monitor has really
hidden the desktop. With `-w`, `swayidle` waits for that before it lets the
computer sleep. So the desktop is not on the screen when the computer wakes up.

Start Seaside with `exec seaside` if you lock your screen. Otherwise the console
is still logged in behind Seaside, and anyone can use it if Seaside ever crashes.
With `exec`, the login ends together with Seaside. To start it like that at
every login on the first console, add this line to the end of `~/.zprofile` or
`~/.bash_profile`:

```sh
[ "$(tty)" = /dev/tty1 ] && exec seaside
```

Log out of other consoles before you leave the computer. The lock covers the
desktop only.

While the session is locked:

- **Nothing shows the desktop.** Monitors that wake up or are plugged in start
  black. Behind a see-through lock screen there is only black, and no blur.
  Screenshots and screen sharing show the lock screen. Sharing a single window
  pauses until you unlock.
- **Input goes to the lock screen only.** The one shortcut that works is
  **Ctrl+Alt+F1** to **F12** for another virtual terminal. Media keys and
  on-screen keyboards do not work.
- **Nothing controls the desktop.** Taskbars, workspace buttons and most
  `seasidectl` commands are refused, also `seasidectl exit`. Apps keep running,
  and new windows open behind the lock. [Details](ipc.md#while-the-session-is-locked)
- **Displays still turn off** after `display_off_after_minutes`, also while a
  game or a video is open behind the lock.

If the lock screen crashes, the monitors turn dark red and the session stays
locked. Switch to another virtual terminal, log in, run
`systemd-run --user swaylock`, and switch back. Then type your password as
usual.

The lock keeps out people, not programs. Any program that runs as your user can
start a lock screen, and a clipboard manager keeps recording what apps copy.
[Sandboxed apps](#sandboxed-apps) cannot lock the session.

### Sandboxed apps

Seaside recognises Flatpak apps, and any other sandbox that uses the Wayland
security context protocol (`wp_security_context_v1`). There is nothing to set
up.

- **What they can do.** Show windows, take input, copy and paste, keep the
  screen awake and ask for focus, like any other app.
- **What they cannot do.** Record the screen or other windows, list or control
  windows, see or switch workspaces, see when you are away, lock the session, read
  the clipboard in the background, add panels or overlays, or type into other
  apps. Screen sharing goes through the desktop portal instead, where you choose
  what to share.
- **Limits.** Many Flatpak apps also have X11 access, which Seaside cannot
  restrict. Over X11 they can watch other X11 apps and use the clipboard in the
  background. `flatpak override --user --nosocket=x11 --nosocket=fallback-x11 APP`
  turns that off for one app. Their X11 popups that belong to no window open as
  ordinary windows instead of above all windows. Seaside recognises Flatpak X11
  apps by the `.flatpak-info` file at the root of their sandbox, so other
  sandboxes that hand over the X11 socket look like any other X11 app.
  A sandbox that hands the normal Wayland socket to its
  app, such as a plain `bwrap` command, looks like any other program.

## Troubleshoot

| Symptom | What to check |
|---|---|
| `seaside FAIL: start on the active Linux console as a foreground job` | Log in on the currently visible virtual console and run `seaside` there as your normal user. `tty` prints a numbered `/dev/ttyN` or the `/dev/pts/N` registered for the active console login. |
| The login has no standard systemd user runtime directory | Check that the normal systemd-managed login set `XDG_RUNTIME_DIR` to `/run/user/` followed by your user ID. Sign into a fresh local TTY if the login environment is stale. |
| `seaside` starts an older version | Run `type -a seaside seasidectl` to check for executables earlier on `PATH`, such as a previous source install under `/usr/local/bin`. Compare `seaside --version` with `/usr/bin/seaside --version`, and check the package version with `pacman -Q seaside`. |
| A service is unavailable in `seasidectl status` | Note the named service and reason. Use `systemctl --user status pipewire.socket wireplumber.service` and `journalctl --user -b` to inspect the relevant login services. If a portal name already belongs to another graphical session, exit that session normally or use another account. Seaside keeps the existing owner. |
| `seaside FAIL stage=seat-drm-renderer` in VirtualBox with 3D disabled | Run `WLR_RENDERER=pixman seaside` from the logged-in console. |
| The console reports a seat, DRM, or hardware-cursor error | Check the `seaside FAIL` line and earlier graphics messages. Seaside requires placement on a hardware cursor plane. On a running output, inspect `seasidectl outputs` and `seasidectl debug render`. |
| The screen is black after launch | Press **Super+Enter**. A working terminal on a black background is the default empty desktop. If the screen remains dark, press a key or move the pointer to wake it and check the console log on exit. |
| A `seasidectl` command cannot connect | Run it as your normal user from the Seaside terminal. It needs the running session's `SEASIDE_SOCKET` or `WAYLAND_DISPLAY` and `XDG_RUNTIME_DIR`. |
| A config error banner persists | Use the path and error from `seasidectl status`. Fix the reported file and save again. |
| Sharing has no picker or stream | Check the application's portal sharing mode and the installed portal backend and Wofi. Review the session log and `journalctl --user -b` for the failing component. If you use a local portal override, compare it with the package's installed routing and chooser defaults. |

For a reproducible startup log, run this on the active TTY as an ordinary
foreground command. After Seaside returns, inspect the log and exit status.

```sh
seaside >"$HOME/seaside-session.log" 2>&1
printf 'Seaside exit status: %s\n' "$?"
tail -n 50 "$HOME/seaside-session.log"
```

Inside a running session, collect detailed frame observations only if needed.
Start tracing, reproduce the issue, then stop and export. The export reply
reports the JSON Lines file path under the Seaside state directory. A trace may
already be stopped if it reached its limit.

```sh
seasidectl trace start
# Reproduce the rendering issue.
seasidectl trace stop
seasidectl trace export
```

Report what you expected, the exact steps, the package version or Git revision,
and the relevant part of the log or trace. Include output mode, renderer and
driver information for display problems. [How to share useful evidence](CONTRIBUTING.md#share-changes-and-evidence)
