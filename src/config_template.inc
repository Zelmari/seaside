R"SEASIDE_DEFAULT(# Seaside v1 — ~/.config/seaside/config.toml
# Every setting is documented here. Edit and save to live-reload unless noted.
# Invalid edits preserve the last valid config and display a persistent error.

[autostart]
# List of shell commands; [] = start nothing (default). Commands run ONCE
# after session preflight. Changing this list needs a Seaside restart.
commands = []

[wallpaper]
# Absolute path to an image. Default is the bundled solid-black image.
# Uses fixed aspect-preserving cover/crop; no wallpaper fit option in v1.
path = "/usr/share/seaside/wallpapers/black.png"

[colors]
# Seaside picks colors from the wallpaper and writes them, for other apps, to
# ~/.cache/seaside/colors/ ($XDG_CACHE_HOME): colors.json, colors.sh,
# colors.css, colors-gtk.css, foot.ini, kitty.conf and alacritty.toml.
# Names: background, surface, surface_variant, foreground, foreground_muted,
# accent, accent_variant, on_accent, color0..color15 (terminal colors) and
# accent_100..accent_900 (light to dark). They follow [appearance].color_scheme.
# false = no colors; "colors:NAME" settings then use their fallback.
enabled = true
# Files to fill in after each change, as { input = "/path", output = "/path" }.
# In the input, {{accent}} becomes #rrggbb, {{accent.hex}} rrggbb and
# {{accent.rgb}} "r, g, b". {{dark.accent}} and {{light.accent}} pick a scheme.
templates = []

[window]
# true = globally tile ordinary windows; false = globally float.
# Changing tiling or layout clears temporary per-window tiling overrides.
tiling = true
# Layout options: "dwindle" (default), "scrolling".
layout = "dwindle"
# User-configurable defaults in logical pixels (see spec for scale behavior):
# outer/inner 0..512; border width 0..64.
gaps_outer = 10
gaps_inner = 5
border_width = 2
# Rounds window corners and their borders: radius 0..128 in logical pixels;
# 0 (default) keeps them square. Fullscreen and maximized windows stay square.
corner_radius = 0
# Quoted RGB hex colors, in the form "#RRGGBB", or "colors:NAME" for a color
# from the wallpaper (see [colors]), such as "colors:accent". If [colors] is
# off, those use the defaults #BFBFBF and #595959.
active_border_color = "#BFBFBF"
inactive_border_color = "#595959"
# false hides title bars in apps that support Wayland decoration negotiation.
titlebars = true
# Allow move gestures to cross display edges or drop onto the other monitor.
allow_edge_drag = false
# Open new windows that cannot change size (dialogs, splash screens) floating
# at their own size instead of in a tile.
float_fixed_size = true

[appearance]
# Global color preference for Seaside and compatible apps. "dark" or "light".
color_scheme = "dark"

[cursor]
# Name of an installed cursor theme, or "auto" (default): XCURSOR_THEME from
# the environment, then your own default theme in ~/.icons or
# ~/.local/share/icons, then the built-in "Seaside" cursors.
theme = "auto"
# Nominal size in logical pixels, 8..128, or "auto" (default): XCURSOR_SIZE, then 24.
size = "auto"

[applications]
# Browser for web links and supported local HTML in Seaside. Use "firefox" or
# the installed desktop entry ID of another browser, such as "chromium.desktop".
default_browser = "firefox"

[applications.open_with]
# Application for local files, as "MIME type" = "application". Use "firefox" or
# an installed desktop entry ID that lists the type, such as "org.gnome.Evince.desktop".
# This table is the complete list. Delete or comment an entry to stop managing that
# type; omitting the whole table uses these defaults.
# Run `gio info -a standard::content-type FILE` to see the type of a file.
"application/pdf" = "firefox"
"application/json" = "firefox"
"application/xml" = "firefox"
"text/xml" = "firefox"  # Some programs report this name for XML files.
"image/svg+xml" = "firefox"
# HTML files use default_browser unless you set them here:
# "text/html" = "firefox"
# "application/xhtml+xml" = "firefox"
# Optional examples. Your image viewer and media player keep these by default:
# "image/png" = "firefox"
# "image/jpeg" = "firefox"
# "video/webm" = "firefox"

[clipboard]
# Clipboard history: true, or false (default). Super+V opens it, and also offers
# to turn it on. Pick an entry to copy it again, then paste as usual.
# WARNING: the history shows everything you copy in plain text, passwords too.
# Only password managers that mark their copies as private are left out. Every
# app you run can read it.
# Keeps the last 50 texts in memory, not in a file on disk. Turning it off or
# exiting Seaside deletes them, and so does `seaside-clipboard clear`.
history = false
# Keep what you copied pasteable after the app you copied it from closes: true
# (default), or false. Seaside keeps text, one image and copied files, in memory
# only, and leaves out copies that a password manager marks as private.
persist = true
# The same for the primary selection, the text you select to paste with the
# middle mouse button: true, or false (default).
persist_primary = false
# The most one copy may hold, in MiB, from 1 to 1024. Larger types are left out.
persist_max_mb = 16

[audio]
# Run `wpctl get-volume @DEFAULT_AUDIO_SINK@` to see the current playback volume.
# Run `wpctl status --name` and copy the name from the Sinks or Sources list.
# "auto" lets WirePlumber choose. These defaults apply to playback and capture.
default_output = "auto"
default_input = "auto"

[power]
# Optional system power profile. Omit to follow the system policy.
# Run `powerprofilesctl list` to see the available profiles. Switch it at run time with
# `seasidectl settings set power.profile NAME`; that saves it here ("system" = omit).
# profile = "balanced"  # "saver", "balanced", or "performance"

[monitors]
# Primary: "auto" (highest supported Hz, then resolution, then connector)
# or a selector: "identity:<as-reported>" / "connector:<output-name>".
# Use `seasidectl outputs` to discover valid monitor selectors.
primary = "auto"
# Optional left-to-right order, independent of the primary display.
# Absent selectors are skipped. Unlisted displays follow in auto order.
# Use automatic positions on every active display when setting this list.
# left_to_right = ["connector:HDMI-A-1", "connector:DP-1"]
# Mode: "auto" = preferred/native resolution + highest Hz at that res.
# Resolution override: "WIDTHxHEIGHT", e.g. "2560x1440".
# Refresh rate override: unquoted positive Hz number, e.g. 180 or 59.94.
# A nominal 180 can select a nearby advertised mode such as 180.003 Hz.
resolution = "auto"
refresh_rate = "auto"
# Fractional scale: finite number 0.5..4.0; 1.0 means 100% (default).
scale = 1.0
# Degrees clockwise: 0 (default), 90, 180, 270.
rotation = 0
# "auto" = auto horizontal layout, or [x, y] logical coords, e.g. [0,0].
position = "auto"

# Optional per-monitor overrides. Repeat this [[monitors.output]] table.
# Exact match options: identity:<as-reported> or connector:<output-name>.
# Omitted fields inherit the corresponding [monitors] defaults.
# [[monitors.output]]
# match = "connector:DP-1"
# resolution = "2560x1440"  # "auto" or WIDTHxHEIGHT
# refresh_rate = 165.0       # "auto" or positive Hz number
# scale = 1.25               # 0.5..4.0, fractions allowed
# rotation = 90              # 0, 90, 180, 270
# position = [1920, 0]       # "auto" or [x, y] logical px

[dwindle]
# New-window target: "focused" (default) or "largest".
insertion = "focused"
# Initial new split allocation ratio: finite 0.05..0.95.
# Existing split orientations recalculate automatically; new side right/bottom.
split_ratio = 0.5

[scrolling]
# New column width as fraction of usable output logical width: 0.10..4.0.
# 0.5 = 50% by default. Per-window minimum widths still take precedence.
default_column_width = 0.5

[input.mouse]
# Pointer profile: "flat" only in v1 (no pointer acceleration).
profile = "flat"
# Pointer speed from -1.0 (slowest) to 1.0 (fastest). 0.0 is the Windows default;
# -0.5 is half that speed and 1.0 is double.
sensitivity = 0.0
# "normal" (default) or "inverse" for mouse wheels and touchpad scrolling.
scroll_direction = "normal"
# Center the cursor when an eligible app explicitly locks it.
auto_center_on_lock = false

[idle]
# Minutes with no activity before display power-off: 0..1440; 0 disables.
# All displays share one deadline. A visible fullscreen app or idle inhibitor keeps them
# awake; the options below add more reasons. None of them apply while locked.
display_off_after_minutes = 15
# Apps that ask through D-Bus keep them awake: browsers playing video, SDL games and
# Flatpak apps use org.freedesktop.ScreenSaver or the Inhibit portal, which Seaside answers.
app_inhibitors = true
# A media player (MPRIS) that is playing keeps them awake while one of its windows is
# visible. Music playing from a hidden window does not.
media_keeps_awake = true
# Games keep them awake while visible: a floating window covering a whole monitor, as
# borderless games use, or a window whose app ID matches game_app_ids.
games_keep_awake = true
# App ID patterns for games; * matches any text, ? one character, case ignored.
# Steam names Proton and X11 games steam_app_<id>.
game_app_ids = ["steam_app_*", "gamescope"]
# Game controller buttons and sticks count as activity, like the keyboard and mouse.
gamepad_activity = true

[render]
# true = attempt direct scanout for eligible frames; false = compose.
# Explicit synchronization is automatically supported as appropriate;
# it is NOT user-configurable. Hardware cursors are mandatory, no option.
direct_scanout = true
# "off" (default), "fullscreen", "always". Switch it at run time with
# `seasidectl adaptive-sync` or an adaptive_sync key; that saves it here.
adaptive_sync = "off"
# Tearing in fullscreen only, when nothing is drawn above the window.
# "client" (default) tears when the app asks: Vulkan with its vsync off.
# "always" also tears apps that never ask, such as OpenGL games, unless they
# mark their content as video or photo. "off" keeps presentation synchronized.
# Browsers rarely mark fullscreen video and X11 apps cannot, so such video
# tears under "always": run `seasidectl tearing client` or use adaptive sync.
# Switch it at run time with `seasidectl tearing off|client|always|toggle`; that saves it here.
# Replaces allow_tearing: true = "client", false = "off"; tearing wins.
tearing = "client"
# "preserve" (default) for aspect ratio / bars, or "stretch" to fill.
fullscreen_aspect = "preserve"
# true = show the "overlay" layer above fullscreen windows; false (default) hides it.
# Volume and notification popups often use this layer. Bars do not, and stay hidden.
# Tearing and direct scanout pause while something is shown above the window.
overlays_over_fullscreen = false

[render.blur]
# Blur the backdrop behind translucent windows, and behind bars that ask
# for it. Off by default.
enabled = false
# Normalized strength from 0.0 (off) to 1.0 (maximum).
strength = 0.5
# Number of blur passes, 1..4. More passes can increase rendering cost.
passes = 2

[animations]
# Smooth window, layout and workspace changes, like Hyprland or niri.
# Off by default. Only the drawing moves: focus, clicks and layout change at once.
# Fullscreen games, the lock screen and the pointer's own drags never animate.
enabled = false
# Speed multiplier, 0.1..10. 2.0 plays everything twice as fast.
speed = 1.0
# Base duration in milliseconds, 0..2000. 0 turns animations off.
duration_ms = 180
# Per-kind durations, 0..2000; each defaults to duration_ms and 0 turns that kind off.
# window_ms: open and close (fade and slight zoom).
# layout_ms: tiles moving, resizing, scrolling, maximize, fullscreen and
# floating windows moved or resized from the keyboard.
# workspace_ms: workspace switches.
# window_ms = 180
# layout_ms = 180
# workspace_ms = 180
# "ease-out-cubic" (default), "ease-out-quint", "ease-out-expo" (snappiest) or "linear".
curve = "ease-out-cubic"
# Workspace switch: "slide" (default, sideways), "slide-vertical" or "fade".
workspace = "slide"

[night_light]
# false (default) or true; manual global hardware-only night light.
# No schedule, per-monitor setting or GPU post-processing fallback.
# Shortcut/IPC changes survive unrelated config edits for this session.
# Changing this enabled value applies it; a new session uses the config value.
enabled = false
# Kelvin 1000..10000 (engineering validation range); default 4500 K APPROVED.
# Disabled by default, so this has no effect until explicitly enabled.
temperature_kelvin = 4500

[keybinds]
# A binding is "Modifier+XKB_Key" = "action [args]"; modifiers are optional.
# Modifiers: Super, Ctrl, Alt, Shift. Examples: Left, Tab, D, Return, F12.
# Drag gestures: Super+MouseLeftDrag and Super+MouseRightDrag.
# All default bindings can be removed or remapped.
# This table is the complete binding map. Delete or comment an entry to disable it.
# Seaside playback shortcut migration is complete.
# An empty [keybinds] table disables all bindings; omitting the table uses defaults.
# Run `seasidectl bindings` to list the shortcuts in use.
"Super+Space" = "exec wofi --show drun"
# Screenshots: "region" lets you drag a rectangle, "screen" captures the active
# monitor, "all" captures every monitor in one picture (optional example below).
"Super+S" = "exec seaside-screenshot region"
"Super+Shift+S" = "exec seaside-screenshot screen"
# Clipboard history; turn it on under [clipboard].
"Super+V" = "exec seaside-clipboard pick"
"Super+Q" = "close_window"
"Super+P" = "toggle_window_pin"
"Super+Shift+E" = "exit"
"Super+D" = "toggle_window_tiling"
"Super+F" = "toggle_window_maximize"
"Super+Shift+F" = "toggle_window_fullscreen"
# Every monitor has its own workspaces 1 through 10. These switch among those
# of the focused monitor. Use 0 for workspace 10.
"Super+1" = "workspace 1"
"Super+2" = "workspace 2"
"Super+3" = "workspace 3"
"Super+4" = "workspace 4"
"Super+5" = "workspace 5"
"Super+6" = "workspace 6"
"Super+7" = "workspace 7"
"Super+8" = "workspace 8"
"Super+9" = "workspace 9"
"Super+0" = "workspace 10"
# Move the focused window to a workspace of its monitor and follow it there.
"Super+Shift+1" = "move_to_workspace 1"
"Super+Shift+2" = "move_to_workspace 2"
"Super+Shift+3" = "move_to_workspace 3"
"Super+Shift+4" = "move_to_workspace 4"
"Super+Shift+5" = "move_to_workspace 5"
"Super+Shift+6" = "move_to_workspace 6"
"Super+Shift+7" = "move_to_workspace 7"
"Super+Shift+8" = "move_to_workspace 8"
"Super+Shift+9" = "move_to_workspace 9"
"Super+Shift+0" = "move_to_workspace 10"
"Super+Left" = "focus left"
"Super+Right" = "focus right"
"Super+Up" = "focus up"
"Super+Down" = "focus down"
"Super+Shift+Left" = "move_window left"
"Super+Shift+Right" = "move_window right"
"Super+Shift+Up" = "move_window up"
"Super+Shift+Down" = "move_window down"
# Focus the monitor before or after this one, left to right, then Super+1
# through Super+0 switch its workspaces. Shift moves the focused window there.
"Super+comma" = "focus_monitor previous"
"Super+period" = "focus_monitor next"
"Super+Shift+comma" = "move_to_monitor previous"
"Super+Shift+period" = "move_to_monitor next"
# Grow or shrink the focused window by 32 pixels: a tile moves its shared edge,
# a scrolling column changes width, and a floating window changes size.
"Super+Ctrl+Left" = "resize_window left 32"
"Super+Ctrl+Right" = "resize_window right 32"
"Super+Ctrl+Up" = "resize_window up 32"
"Super+Ctrl+Down" = "resize_window down 32"
"Alt+Tab" = "cycle_focus_mru"
# Show or hide the named scratchpad on the focused monitor.
"Super+grave" = "toggle_scratchpad"
"Super+MouseLeftDrag" = "move_window"
"Super+MouseRightDrag" = "resize_window"
"Super+Return" = "exec foot"  # Default terminal; installed through Seaside package dependencies.
# Standard media events, including those produced by Fn on supported keyboards.
# Fn/Fn-Lock and physical key positions are keyboard-specific; Fn is not a modifier here.
"XF86AudioPlay" = "media_play_pause"
"XF86AudioPrev" = "media_previous"
"XF86AudioNext" = "media_next"
# External wpctl controls the current default playback device; 5% steps, max 100%.
"XF86AudioLowerVolume" = "exec wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-"
"XF86AudioRaiseVolume" = "exec wpctl set-volume --limit 1 @DEFAULT_AUDIO_SINK@ 5%+"
"XF86AudioMute" = "exec wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle"

# Available action forms (choose your own chords; no hidden defaults):
#   toggle_window_tiling; focus DIR; cycle_focus_mru
#   move_window (mouse drag only); resize_window (mouse drag only)
#   move_window DIR; swap_window DIR; resize_window DIR [DISTANCE]
#   workspace ID; move_to_workspace ID; toggle_scratchpad; move_to_scratchpad
#   focus_monitor DIR|next|previous; move_to_monitor DIR|next|previous
#   toggle_window_pin; toggle_window_maximize; toggle_window_fullscreen
#   toggle_window_always_on_top
#   close_window; night_light on; night_light off; night_light toggle
#   adaptive_sync off|fullscreen|always|toggle
#   media_play_pause; media_previous; media_next
#   exit; exec SHELL_COMMAND
# DIR = left/right/up/down; ID = integer from 1 through 10.
# DISTANCE = optional positive logical pixels, default 32.
# Optional examples (uncomment ONLY those you want):
# "Super+B" = "exec firefox"
# "Super+Ctrl+S" = "exec seaside-screenshot all"
# "Super+Shift+V" = "exec seaside-clipboard clear"  # Empties the clipboard and its history.
# "Super+Shift+grave" = "move_to_scratchpad"
# "Super+A" = "toggle_window_always_on_top"
# "Super+Alt+Left" = "swap_window left"
# "Super+Ctrl+Alt+Left" = "focus_monitor left"
# "Super+N" = "night_light toggle"
# "Super+Y" = "adaptive_sync toggle"
# Any seasidectl command works through exec; `seasidectl --help` lists them, e.g.:
# "Super+T" = "exec seasidectl tearing toggle"
# "Super+F9" = "exec seasidectl settings set power.profile performance"
# "Super+F10" = "exec seasidectl settings set power.profile balanced"
# "Super+Ctrl+Return" = "exec seasidectl launch --workspace 5 -- foot"  # Opens it on a hidden workspace.
# System actions are EXTERNAL commands, e.g.:
# "Super+Shift+R" = "exec systemctl reboot"
# No dedicated power command, confirmation UI or automatic boot into Seaside.
)SEASIDE_DEFAULT"
