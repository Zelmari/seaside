# Socket reference

Seaside listens on a local socket. Through it a script, a bar or an AI agent can
read the state of the session, control it, and follow changes as they happen.
`seasidectl` uses the same socket, so everything it does is described here too.

This page lists every method and every event. For everyday use, start with
[Control the session](user-guide.md#control-the-session) in the user guide.

- [Connect](#connect)
- [Requests and replies](#requests-and-replies)
- [Follow changes without missing any](#follow-changes-without-missing-any)
- [Limits](#limits)
- [Errors](#errors)
- [Shared values](#shared-values)
- [Queries](#queries): read the state
- [Actions](#actions): change something
- [Automation](#automation): type and click in a hidden window
- [Tracing](#tracing): record how frames reach the display
- [Events](#events): get told about changes

## Connect

The socket is a Unix stream socket. Its path is:

1. `$SEASIDE_SOCKET`, if it is set. Seaside sets it for the apps it starts.
2. Otherwise `$XDG_RUNTIME_DIR/seaside/$WAYLAND_DISPLAY.sock`, for example
   `/run/user/1000/seaside/wayland-1.sock`.

Only processes of the user who runs the session may connect. Seaside closes a
connection from any other user without a reply. A Flatpak app cannot reach the
socket unless you give it access to `$XDG_RUNTIME_DIR/seaside`.

There is no greeting and no login. Connect and send a request.

## Requests and replies

Each message is one JSON object on one line, in UTF-8, ending with a newline.
This request asks which window has the keyboard:

```json
{"v":1,"id":1,"method":"query.focus","params":{}}
```

Seaside answers with one line:

```json
{"v":1,"id":1,"seq":57,"ok":true,"result":{"window_id":12,"output_id":"out-1","workspace_id":2}}
```

A failed request gets an `error` instead of a `result`:

```json
{"v":1,"id":2,"seq":57,"ok":false,"error":{"code":"no_target","message":"No eligible target for this action"}}
```

`seasidectl` prints the same line, so it is a quick way to see what a reply
looks like. This query is `seasidectl focus`.

A request has exactly these four fields. All of them are required.

| Field | Type | Meaning |
|---|---|---|
| `v` | integer | Protocol version, always `1` |
| `id` | integer from 0 to 9007199254740991 | Your number for this request. The reply repeats it. |
| `method` | string | One of the methods on this page |
| `params` | object | The method's parameters, or `{}` |

A reply has these fields:

| Field | Type | Meaning |
|---|---|---|
| `v` | integer | Protocol version, always `1` |
| `id` | integer or null | The ID of the request. Null if Seaside could not read it. |
| `seq` | integer | Number of the last event before this reply. See [below](#follow-changes-without-missing-any). |
| `ok` | boolean | Whether the request succeeded |
| `result` | object | The answer, only if `ok` is true |
| `error` | object | `code` and `message`, only if `ok` is false |

An event looks different: it has `event` and `data`, and no `id`.

```json
{"v":1,"event":"window.destroyed","seq":58,"data":{"window_id":12}}
```

| Field | Type | Meaning |
|---|---|---|
| `v` | integer | Protocol version, always `1` |
| `event` | string | One of the [events](#events) on this page |
| `seq` | integer | Number of this event. Every event in the session gets the next number. |
| `data` | object | What changed |

Some rules to know:

- You can send several requests without waiting. Use a new `id` for each. An
  `id` can be used again once its reply has arrived.
- Replies come in the order of the requests, with four exceptions that take
  longer and answer when they are done: `action.launch_workspace`,
  `action.night_light_set`, `action.settings_update` and `trace.export`. Match
  replies to requests by `id`.
- Unknown parameters are an error, not ignored. So are repeated keys, a byte
  order mark and NUL bytes.
- Fields may be added to results and events later. Ignore the ones you do not
  know.
- The examples on this page show IDs, names and paths from a made-up session.
  Long ones are spread over several lines. On the socket, each is one line.

## Follow changes without missing any

Subscribe first, then ask for the current state, then apply the events. This
order misses nothing:

1. Send `events.subscribe`. From its reply on, every change arrives as an event.
2. Send the queries you need. Each reply has a `seq`, the number of the last
   event before the reply was made. The reply already includes that event and
   all earlier ones.
3. For every event, compare its `seq` with that of the reply. If it is not
   higher, skip the event. Otherwise, apply it.

If you query first and subscribe later, a change between the two is lost.

An event can repeat what a query has already told you. Set the values from the
event instead of counting changes, and a repeat does no harm.

This program keeps a list of the open windows and prints it after each change:

```python
#!/usr/bin/env python3
import json
import os
import socket


class Seaside:
    def __init__(self):
        path = os.environ.get("SEASIDE_SOCKET") or (
            f"{os.environ['XDG_RUNTIME_DIR']}/seaside/"
            f"{os.environ['WAYLAND_DISPLAY']}.sock"
        )
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.connect(path)
        self.lines = self.socket.makefile("r", encoding="utf-8", newline="\n")
        self.last_id = 0
        self.waiting = []  # events that arrived while waiting for a reply

    def read(self):
        line = self.lines.readline()
        if not line:
            raise SystemExit("Seaside closed the connection")
        return json.loads(line)

    def request(self, method, **params):
        self.last_id += 1
        request = dict(v=1, id=self.last_id, method=method, params=params)
        self.socket.sendall(json.dumps(request).encode() + b"\n")
        while True:
            reply = self.read()
            if "event" in reply:
                self.waiting.append(reply)
            elif not reply["ok"]:
                raise RuntimeError(f"{method}: {reply['error']['message']}")
            else:
                return reply

    def next_event(self):
        return self.waiting.pop(0) if self.waiting else self.read()


def show(windows):
    titles = [row["title"] for row in windows.values() if row["mapped"]]
    print(titles, flush=True)


seaside = Seaside()
seaside.request(
    "events.subscribe",
    events=[
        "window.mapped",
        "window.unmapped",
        "window.destroyed",
        "window.metadata_changed",
    ],
)
reply = seaside.request("query.windows")
windows = {row["id"]: row for row in reply["result"]["windows"]}
show(windows)

while True:
    event = seaside.next_event()
    if event["seq"] <= reply["seq"]:
        continue  # the query already included this change
    name, data = event["event"], event["data"]
    window_id = data["window_id"]
    if name == "window.mapped":
        windows[window_id] = data
    elif name == "window.destroyed":
        windows.pop(window_id, None)
    elif name == "window.unmapped" and window_id in windows:
        windows[window_id]["mapped"] = False
    elif name == "window.metadata_changed" and window_id in windows:
        windows[window_id].update(data)
    show(windows)
```

## While the session is locked

A lock screen hides the desktop. From that moment until it is unlocked, the
socket gives away nothing about your windows and changes nothing:

- These methods still work: `query.status`, `query.version`, `query.colors`
  and `events.subscribe`. Every other one fails with `locked`, also `action.exit`.
- These events are still sent: `session.lock_changed`, `settings.changed`,
  `settings.effective_changed`, `config.error`, `config.recovered`,
  `integration.failed`, `integration.recovered` and `colors.changed`. All
  others wait.
- When the session is unlocked, `session.lock_changed` comes first. Then come
  the events for what has changed behind the lock. A window that asked for
  attention shows that in `window.changed` only. There is no `window.attention` for it.
- A query that was refused has told you nothing. Send it again after
  `session.lock_changed` says that `locked` is false.

[How to lock the session](user-guide.md#lock-the-screen)

## Limits

| Limit | Value | What happens beyond it |
|---|---|---|
| Size of a request | less than 64 KiB, with the newline | `invalid_request`. If the line has not ended by then, Seaside also closes the connection. |
| Nesting in a request | 16 objects or arrays inside each other | `invalid_request` |
| Size of a reply | 1 MiB | `response_too_large` |
| Connections | 64 | Seaside closes a new connection without a reply |
| Unanswered requests on a connection | 32 | Seaside reads the next one after a reply has gone out |
| Unread messages for a connection | 256 messages or 1 MiB | Seaside closes the connection |

The last limit matters if you subscribe to events. Read them promptly, even if
you handle them later. If Seaside closes your connection, connect again,
subscribe again and query again, because events may have been lost.

There is no timeout. A connection can stay open and idle for the whole session.

## Errors

The `code` never changes its meaning, so test for that. The `message` is a
sentence for people and may be reworded.

Any request can fail with these:

| Code | Meaning |
|---|---|
| `invalid_request` | The line is not a valid request: broken JSON, a wrong or missing field, an `id` still in use, or too large |
| `unsupported_version` | `v` is not `1` |
| `unknown_method` | There is no such method |
| `invalid_args` | A parameter is missing, unknown, of the wrong type or out of range |
| `internal_error` | Something failed inside Seaside. The session log may say more. |
| `response_too_large` | The reply would be larger than 1 MiB |

Actions, automation and tracing also use these:

| Code | Meaning |
|---|---|
| `not_ready` | The session is still starting or already ending. Queries work even then, and so does `action.exit`. |
| `locked` | The session is [locked](#while-the-session-is-locked). Most queries fail with this too. |
| `no_target` | There is nothing to act on, such as no focused window or no monitor |
| `not_found` | No window has the given ID |
| `invalid_state` | The target exists but cannot do this now |

Codes that belong to a few methods are explained there:

| Methods | Codes |
|---|---|
| [`action.settings_update`](#actionsettings_update), [`action.night_light_set`](#actionnight_light_set) | `settings_conflict`, `settings_busy`, `settings_write_failed`, `settings_apply_timeout`, `config_rejected` |
| [`action.launch_workspace`](#actionlaunch_workspace) | `workspace_visible`, `unsupported_launch`, `launch_failed` |
| [Tracing](#tracing) | `trace_already_running`, `trace_not_running` |
| [Automation](#automation) | `already_open`, `paused`, `awaiting_devices`, `target_lost`, `unsupported_client`, `invalid_target`, `stale_frame`, `outside_target`, `input_held`, `busy` |

## Shared values

**Window IDs** are positive integers. A window keeps its ID while it exists, and
no other window gets that ID in the same session.

**Output IDs** are strings such as `"out-1"`. An output is a monitor. It keeps
its ID for the whole session, also while it is unplugged. To recognise a monitor
in the next session, use its `identity_selector` from
[`query.outputs`](#queryoutputs).

**Workspaces** are numbered from 1 to 10 on each monitor, so every monitor has
its own workspace 3. A workspace is a number together with the monitor it
belongs to. Results and events that name a workspace also name that monitor in
`output_id` or `owner_output_id`. The scratchpad has no number and no monitor
of its own. Where a result or event names a workspace, it has one of these two
forms:

- a numbered workspace: `"workspace_id": 3`
- the scratchpad: `"workspace_id": null, "workspace_name": "scratchpad"`

Methods that take a `workspace_id` also take an optional `output_id`. Without
it, the number counts on the active monitor, or for methods that act on a
window, on that window's monitor. An `output_id` must name a monitor that is
plugged in, or the method fails with `not_found`.

When a monitor is unplugged, its windows wait on the workspaces with the same
numbers of the primary monitor. When it comes back, they return to it, unless
you moved them meanwhile. A window that opens for an unplugged monitor, for
example from [`action.launch_workspace`](#actionlaunch_workspace), waits the
same way.

If there is no workspace at all, `workspace_id` is null and `workspace_name` is
missing.

`workspace_name` is only there for the scratchpad. If you keep a window's row and
update it from `window.changed`, remove the old `workspace_name` first.
Otherwise it stays after the window has left the scratchpad.

**Positions and sizes** are in logical pixels, which are the pixels of the
screen divided by the monitor's scale. Fields that differ say so.

**A window is mapped** while it has something to show, also on a hidden
workspace. An app can create a window before it is mapped and keep it after.

**`reason` and `message`** are short texts for people. Show them, but do not
make decisions from them, unless this page lists their values.

## Queries

Queries read the state and change nothing. They work from the moment the socket
exists until the session has ended. While the session is
[locked](#while-the-session-is-locked), only `query.status`, `query.version`
and `query.colors` do.

### `query.status`

Tells whether the session is ready, which configuration is active, and how the
services around it are doing.

No parameters. Command: `seasidectl status`

| Field | Type | Meaning |
|---|---|---|
| `ready` | boolean | Whether actions are accepted |
| `phase` | string | `starting`, `ready` or `stopping` |
| `locked` | boolean | Whether the session is locked and no monitor shows the desktop any more. It is then safe to suspend the computer. |
| `lock_screen` | boolean | Whether a lock screen is running. If `locked` is true and this is false, the lock screen has crashed, and a new one has to be started. |
| `config` | object | The same as the result of [`query.config`](#queryconfig) |
| `last_error` | object or null | The last problem with the configuration, a monitor's settings or the recovery copy. Has the fields of `config.error`. |
| `integrations` | object | One entry each for `systemd`, `pipewire`, `portal-frontend`, `gtk-backend` and `capture-backend` |
| `audio` | object | The preferred playback device in `output` and the preferred microphone in `input` |
| `appearance` | object | `color_scheme` is `dark` or `light` |
| `power`, `cursor`, `applications` | object | The same as in [`query.settings`](#querysettings) |

Each integration has a `state`: `checking`, `available` or `unavailable`. If it
is unavailable, `reason` is one of `missing`, `activation-failed`,
`wrong-environment`, `incompatible`, `timeout`, `disconnected`, `internal-error`
or `dependency-unavailable`. The last one comes with `dependency`, the name of
the integration it waits for. The others come with `native_error`, a negative
system error number, or 0.

Each audio entry has `requested`, the configured device name or `auto`,
`effective`, the PipeWire name of the device in use or null, and `state`:
`auto`, `checking`, `device-unavailable`, `applied` or `pending`.

```json
{"v":1,"id":1,"method":"query.status","params":{}}
```

```json
{"v":1,"id":1,"seq":57,"ok":true,"result":{
  "ready":true,
  "phase":"ready",
  "locked":false,
  "lock_screen":false,
  "config":{"path":"/home/sam/.config/seaside/config.toml","source":"user",
    "active_layout":"dwindle","active_tiling":true,"recovery_persisted":true,"error":null},
  "last_error":null,
  "integrations":{
    "systemd":{"state":"available"},
    "pipewire":{"state":"available"},
    "portal-frontend":{"state":"unavailable","reason":"timeout","native_error":-110},
    "gtk-backend":{"state":"unavailable","reason":"dependency-unavailable",
      "dependency":"portal-frontend"},
    "capture-backend":{"state":"checking"}},
  "audio":{
    "output":{"requested":"auto","effective":"alsa_output.pci-0000_00_1f.3.analog-stereo",
      "state":"auto"},
    "input":{"requested":"auto","effective":null,"state":"auto"}},
  "appearance":{"color_scheme":"dark"},
  "power":{"requested":"system","effective":"balanced",
    "available":["saver","balanced","performance"],"state":"system"},
  "cursor":{
    "theme":{"requested":"auto","effective":"Adwaita","source":"user-default"},
    "size":{"requested":"auto","effective":24,"source":"built-in"},
    "message":null},
  "applications":{
    "default_browser":{"requested":"firefox","state":"applied",
      "effective":{"x-scheme-handler/http":"firefox.desktop",
        "x-scheme-handler/https":"firefox.desktop","text/html":"firefox.desktop",
        "application/xhtml+xml":"firefox.desktop"},
      "message":null},
    "open_with":{}}}}
```

### `query.version`

Tells which Seaside is running and what its socket can do.

No parameters. Command: `seasidectl version`

| Field | Type | Meaning |
|---|---|---|
| `version` | string | The version of the running session |
| `revision` | string | The Git commit it was built from, or `unknown` |
| `protocol` | integer | The protocol version, `1`, to send as `v` |
| `methods` | array of strings | Every method this session knows |
| `events` | array of strings | Every event this session can send |

A script that should also work with other versions of Seaside can look for a
name in `methods` or `events` before using it. Versions that do not have this
method yet answer with `unknown_method`.

```json
{"v":1,"id":15,"method":"query.version","params":{}}
```

This reply is shortened to two methods and two events.

```json
{"v":1,"id":15,"seq":57,"ok":true,"result":{
  "version":"2.4.0",
  "revision":"5ce98c9f4b1f0c5d3a7e2b8c6d9f0a1b2c3d4e5f",
  "protocol":1,
  "methods":["query.status","query.version"],
  "events":["window.mapped","window.unmapped"]}}
```

### `query.config`

Tells where the active configuration came from and what is wrong with the file,
if anything.

No parameters. `seasidectl status` shows the same in its `config` field.

| Field | Type | Meaning |
|---|---|---|
| `path` | string | The user's configuration file |
| `source` | string | Where the active configuration came from: `user` (that file), `last_good` (the recovery copy) or `defaults` |
| `active_layout` | string | `dwindle` or `scrolling` |
| `active_tiling` | boolean | Whether new windows are tiled |
| `recovery_persisted` | boolean | Whether the active configuration is saved as the recovery copy |
| `error` | object or null | Why the file was rejected. Null if it is fine. |

The error has these fields:

| Field | Type | Meaning |
|---|---|---|
| `component` | string | `config` here. In `last_error` it can also be `config.persistence` or `output`. |
| `message` | string | What is wrong |
| `path` | string or null | The file |
| `line` | integer or null | The line in the file, counted from 1 |
| `field` | string or null | The setting, such as `render.tearing` |

```json
{"v":1,"id":2,"method":"query.config","params":{}}
```

```json
{"v":1,"id":2,"seq":57,"ok":true,"result":{
  "path":"/home/sam/.config/seaside/config.toml",
  "source":"user",
  "active_layout":"dwindle",
  "active_tiling":true,
  "recovery_persisted":true,
  "error":{"component":"config","message":"Expected an integer",
    "path":"/home/sam/.config/seaside/config.toml","line":14,"field":"window.gaps_inner"}}}
```

### `query.settings`

Reads the settings that `action.settings_update` can change, with their effect.

No parameters. Command: `seasidectl settings`

| Field | Type | Meaning |
|---|---|---|
| `revision` | integer | Changes each time a new configuration takes effect. Pass it to [`action.settings_update`](#actionsettings_update) to avoid overwriting a newer change. |
| `keybinds` | array | The same as `bindings` in [`query.bindings`](#querybindings) |
| `night_light` | object | The same as the result of [`query.night_light`](#querynight_light) |
| `idle` | object | `display_off_after_minutes`, from 0 (never) to 1440 |
| `window` | object | `allow_edge_drag` and `float_fixed_size`, booleans |
| `clipboard` | object | `history`, a boolean |
| `render` | object | `tearing` is the mode, as in [`query.tearing`](#querytearing). `overlays_over_fullscreen` is a boolean. `adaptive_sync` is the whole result of [`query.adaptive_sync`](#queryadaptive_sync). |
| `power` | object | The power profile, see below |
| `cursor` | object | The cursor theme and size, see below |
| `applications` | object | The default apps, see below |

`power` has these fields:

| Field | Type | Meaning |
|---|---|---|
| `requested` | string | `saver`, `balanced`, `performance`, or `system` to leave the profile alone |
| `effective` | string or null | The profile in use, or null if unknown |
| `available` | array of strings | The profiles this computer offers |
| `state` | string | `system`, `checking`, `applied`, `changed-externally` (another program changed it afterwards), `unsupported` (this computer does not offer it), `denied` (no permission) or `unavailable` (no power profile service) |

`cursor` has a `theme` and a `size`, and a `message` that explains a problem or
is null. Both have `requested` (the configured value or `auto`), `effective`
(the value in use) and `source` (`config`, `environment`, `user-default` or
`built-in`).

`applications` has `default_browser` and `open_with`. The second has one entry
for each configured file type, with the type as the key. Each has these fields:

| Field | Type | Meaning |
|---|---|---|
| `requested` | string | The configured app |
| `state` | string | `checking`, `applied`, `unavailable` (the app is missing or does not fit), `external-override` (another file decides), `not-effective` (the desktop still opens another app), `mimeapps-error` or `lookup-error` |
| `effective` | string, object or null | The app that opens the file type, or null. For the browser, an object with one entry for each of its four types. |
| `message` | string or null | An explanation of the problem |

```json
{"v":1,"id":3,"method":"query.settings","params":{}}
```

```json
{"v":1,"id":3,"seq":57,"ok":true,"result":{
  "revision":4,
  "keybinds":[{"chord":"Super+Return","action":"exec foot"},
    {"chord":"Super+Q","action":"close_window"}],
  "night_light":{"configured_enabled":true,"enabled":true,"temperature_kelvin":4500,
    "outputs":[{"output_id":"out-1","supported":true,"applied":true,"reason":null}]},
  "idle":{"display_off_after_minutes":15},
  "window":{"allow_edge_drag":true,"float_fixed_size":true},
  "clipboard":{"history":false},
  "render":{"tearing":"client","overlays_over_fullscreen":false,
    "adaptive_sync":{"mode":"fullscreen","outputs":[{"output_id":"out-1","supported":true,
      "applied":false,"reason":null,"requested":false,"pending":false}]}},
  "power":{"requested":"balanced","effective":"balanced",
    "available":["saver","balanced","performance"],"state":"applied"},
  "cursor":{
    "theme":{"requested":"auto","effective":"Adwaita","source":"user-default"},
    "size":{"requested":32,"effective":32,"source":"config"},
    "message":null},
  "applications":{
    "default_browser":{"requested":"firefox","state":"applied",
      "effective":{"x-scheme-handler/http":"firefox.desktop",
        "x-scheme-handler/https":"firefox.desktop","text/html":"firefox.desktop",
        "application/xhtml+xml":"firefox.desktop"},
      "message":null},
    "open_with":{"application/pdf":{"requested":"org.gnome.Evince.desktop","state":"applied",
      "effective":"org.gnome.Evince.desktop","message":null}}}}}
```

### `query.colors`

Reads the colors that Seaside took from the wallpaper. They are the same as in
`colors.json` in `directory`. See
[Colors from the wallpaper](user-guide.md#colors-from-the-wallpaper).

No parameters. Command: `seasidectl colors`

| Field | Type | Meaning |
|---|---|---|
| `enabled` | boolean | Whether `[colors].enabled` is on. If not, the colors are null. |
| `directory` | string | The folder with the generated files |
| `version` | integer | Version of this layout, always `1` |
| `wallpaper` | string or null | The wallpaper the colors come from. Null for the bundled one. |
| `scheme` | string or null | `dark` or `light`, from `[appearance].color_scheme` |
| `colors` | object or null | Each name, such as `accent`, with its `#rrggbb` color in this scheme |
| `dark` | object or null | The same names, always for a dark scheme |
| `light` | object or null | The same names, always for a light scheme |
| `extracted` | array | The main colors of the image, most common first |
| `extracted[].color` | string | `#rrggbb` |
| `extracted[].weight` | number | Its share of the image, from 0 to 1 |

The names are `background`, `surface`, `surface_variant`, `foreground`,
`foreground_muted`, `accent`, `accent_variant`, `on_accent`, the terminal
colors `color0` to `color15`, and `accent_100` to `accent_900`, from light to
dark.

```json
{"v":1,"id":12,"method":"query.colors","params":{}}
```

```json
{"v":1,"id":12,"seq":57,"ok":true,"result":{
  "enabled":true,"directory":"/home/sam/.cache/seaside/colors","version":1,
  "wallpaper":"/home/sam/Pictures/beach.jpg","scheme":"dark",
  "colors":{"background":"#170d05","foreground":"#eee6e0","accent":"#d9821e","...":"..."},
  "dark":{"background":"#170d05","...":"..."},"light":{"background":"#fdf5ee","...":"..."},
  "extracted":[{"color":"#348d7b","weight":0.261},{"color":"#d9821e","weight":0.162}]}}
```

### `query.bindings`

Lists the active keyboard and mouse shortcuts.

No parameters. Command: `seasidectl bindings`

| Field | Type | Meaning |
|---|---|---|
| `bindings` | array | One entry for each shortcut |
| `bindings[].chord` | string | The keys, such as `Super+Shift+Q` |
| `bindings[].action` | string | The action, as written in the configuration |

```json
{"v":1,"id":4,"method":"query.bindings","params":{}}
```

```json
{"v":1,"id":4,"seq":57,"ok":true,"result":{"bindings":[
  {"chord":"Super+Return","action":"exec foot"},
  {"chord":"Super+1","action":"workspace 1"}]}}
```

### `query.outputs`

Lists the monitors known in this session, also those that are unplugged or
switched off.

No parameters. Command: `seasidectl outputs`

| Field | Type | Meaning |
|---|---|---|
| `outputs` | array | One entry for each monitor |
| `outputs[].id` | string | The output ID |
| `outputs[].connector` | string | The port, such as `DP-1` |
| `outputs[].selector` | string | `connector:` and the port, for use in the configuration |
| `outputs[].identity_selector` | string or null | `identity:` and a name for this very monitor, for use in the configuration. Null if the monitor reports no serial number. |
| `outputs[].connected` | boolean | Whether it is plugged in |
| `outputs[].enabled` | boolean | Whether Seaside uses it. A sleeping monitor stays enabled. |
| `outputs[].primary` | boolean | Whether it is the primary monitor |
| `outputs[].focused` | boolean | Whether it is the active monitor |
| `outputs[].power_state` | string | `awake`, `asleep` or `disabled` |
| `outputs[].disabled_reason` | string or null | Why Seaside does not use it |
| `outputs[].position` | object | `x` and `y` of its top left corner, in logical pixels |
| `outputs[].scale` | number | The scale, such as `1.5` |
| `outputs[].rotation` | integer | 0, 90, 180 or 270 degrees |
| `outputs[].mode` | object or null | `width` and `height` in screen pixels, before rotation, and `refresh_millihz`, where 60000 is 60 Hz |
| `outputs[].hardware_cursor` | boolean or null | Whether the display hardware draws the cursor. Null while asleep or disabled. |
| `outputs[].adaptive_sync` | object | `supported`, `applied` and `reason`, as in [`query.adaptive_sync`](#queryadaptive_sync) |
| `outputs[].tearing` | object | `supported`, `applied`, `reason` and `source`, as in [`query.tearing`](#querytearing) |
| `outputs[].night_light` | object | `supported`, `applied` and `reason`, as in [`query.night_light`](#querynight_light) |
| `outputs[].workspace_id` | integer or null | The workspace it shows. For the scratchpad, see [Shared values](#shared-values). |

```json
{"v":1,"id":5,"method":"query.outputs","params":{}}
```

```json
{"v":1,"id":5,"seq":57,"ok":true,"result":{"outputs":[{
  "id":"out-1",
  "connector":"DP-1",
  "selector":"connector:DP-1",
  "identity_selector":"identity:Example Corp EX2700 0001",
  "connected":true,
  "enabled":true,
  "primary":true,
  "focused":true,
  "power_state":"awake",
  "disabled_reason":null,
  "position":{"x":0,"y":0},
  "scale":1.5,
  "rotation":0,
  "mode":{"width":2560,"height":1440,"refresh_millihz":143998},
  "hardware_cursor":true,
  "adaptive_sync":{"supported":true,"applied":false,"reason":null},
  "tearing":{"supported":true,"applied":false,"reason":null,"source":null},
  "night_light":{"supported":true,"applied":true,"reason":null},
  "workspace_id":2}]}}
```

`seasidectl outputs --focused-connector` prints only the port of the active
monitor.

### `query.workspaces`

Lists the ten workspaces of each monitor of this session, and the scratchpad.

No parameters. Command: `seasidectl workspaces`

| Field | Type | Meaning |
|---|---|---|
| `workspaces` | array | Workspaces 1 to 10 of the first monitor, then those of the next, in the order the monitors first appeared |
| `workspaces[].id` | integer | The number of the workspace on its monitor |
| `workspaces[].owner_output_id` | string or null | The monitor the workspace belongs to. It stays the same while that monitor is missing. Null only before the first monitor appears. |
| `workspaces[].output_id` | string or null | The monitor that shows the workspace, or would show it. Null while its monitor is unplugged. |
| `workspaces[].visible` | boolean | Whether it is on a monitor now |
| `workspaces[].focused` | boolean | Whether it is the active workspace |
| `scratchpad` | object | `name` is `scratchpad`. `visible` and `focused` are as above. `output_id` is the monitor that shows it, or null while it is hidden. |

```json
{"v":1,"id":6,"method":"query.workspaces","params":{}}
```

This reply is shortened to two of the ten workspaces of one monitor.

```json
{"v":1,"id":6,"seq":57,"ok":true,"result":{
  "workspaces":[
    {"id":1,"owner_output_id":"out-1","output_id":"out-1","visible":false,"focused":false},
    {"id":2,"owner_output_id":"out-1","output_id":"out-1","visible":true,"focused":true}],
  "scratchpad":{"name":"scratchpad","output_id":null,"visible":false,"focused":false}}}
```

### `query.windows`

Lists all windows, also those on hidden workspaces and those not mapped yet.

No parameters. Command: `seasidectl windows`

| Field | Type | Meaning |
|---|---|---|
| `windows` | array | One entry for each window, ordered by ID |
| `windows[].id` | integer | The window ID |
| `windows[].title` | string | The title, at most 4096 bytes. Empty if the app set none. |
| `windows[].app_id` | string | The name the app gives itself, such as `foot`, at most 1024 bytes. Empty if the app set none. |
| `windows[].icon_name` | string or null | The icon's name in the icon theme, if the app set one, at most 255 bytes |
| `windows[].has_icon_bitmap` | boolean | Whether the app supplied a picture. Get it with [`query.window_icon`](#querywindow_icon). |
| `windows[].workspace_id` | integer or null | The window's workspace. For the scratchpad, see [Shared values](#shared-values). |
| `windows[].output_id` | string or null | The monitor its workspace belongs to, also while the workspace is hidden. Null without a monitor. |
| `windows[].identifier` | string or null | The ID the same window has in the `ext_foreign_toplevel_list_v1` Wayland protocol, for live thumbnails. Null while it is not mapped. |
| `windows[].sandbox` | object or null | The sandbox the app runs in, see below. Null if none is known, and while the window is not mapped. |
| `windows[].mapped` | boolean | Whether the window has something to show |
| `windows[].floating` | boolean | Whether it is outside the tiling layout |
| `windows[].fullscreen` | boolean | Whether it is fullscreen |
| `windows[].maximized` | boolean | Whether it is maximized |
| `windows[].pinned` | boolean | Whether it stays visible on every workspace of its monitor |
| `windows[].always_on_top` | boolean | Whether it stays above other windows |
| `windows[].attention` | boolean | Whether the app asked for attention and you have not looked yet |
| `windows[].last_focused` | integer or null | When the window last had the keyboard. A higher number means more recently. Null if it has not had the keyboard since it was mapped. |

`sandbox` has two fields: `engine`, such as `org.flatpak`, and `app_id`, the
name the sandbox knows the app by. The sandbox sets them, so the app cannot fake
them, unlike the `app_id` of the window. A null `sandbox` does not prove that an
app is not sandboxed. A sandboxed app that connects over X11 is not recognised,
for example.

Sort by `last_focused`, highest first, for the order of a window switcher such
as Alt+Tab. The numbers only compare with each other. After a
[`window.focused`](#windowfocused) event, the window it names is the most
recent one: no `window.changed` event is sent for this field. See
[Alt+Tab in a shell](user-guide.md#alttab-in-a-shell).

```json
{"v":1,"id":7,"method":"query.windows","params":{}}
```

```json
{"v":1,"id":7,"seq":57,"ok":true,"result":{"windows":[{
  "id":12,
  "title":"notes.txt",
  "app_id":"org.example.Editor",
  "icon_name":null,
  "has_icon_bitmap":false,
  "workspace_id":2,
  "output_id":"out-1",
  "identifier":"3f2a9c51d07be84692ac04be71d5f038",
  "sandbox":{"engine":"org.flatpak","app_id":"org.example.Editor"},
  "mapped":true,
  "floating":false,
  "fullscreen":false,
  "maximized":false,
  "pinned":false,
  "always_on_top":false,
  "attention":false,
  "last_focused":41}]}}
```

### `query.window_icon`

Gets the icon an app supplied for one of its windows.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | yes | window ID |

Command: `seasidectl window icon ID`

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| `icon_name` | string or null | The icon's name in the icon theme |
| `png_base64` | string or null | The picture as a PNG file in Base64, at most 64 by 64 pixels |

Use the named icon if your icon theme has it, and the picture otherwise. Both
are null if the app supplied neither. Fails with `not_found` if there is no such
window.

```json
{"v":1,"id":8,"method":"query.window_icon","params":{"window_id":12}}
```

```json
{"v":1,"id":8,"seq":57,"ok":true,"result":{
  "window_id":12,"icon_name":"accessories-text-editor","png_base64":null}}
```

### `query.window_capture`

Gets what a program needs to record one window with the Wayland capture
protocols, and to send input to it.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | yes | window ID |

Command: `seasidectl window screenshot ID --output FILE` uses this and saves the
picture as a PNG file.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| `display` | string | Path of the Wayland socket to connect to |
| `identifier` | string | The window's ID in the `ext_foreign_toplevel_list_v1` protocol, as in [`query.windows`](#querywindows) |
| `frame_id` | integer | Number of the current capture geometry. It changes when the size or position of the content changes and when the window is mapped again. [Automation](#automation) asks for it. |
| `surface_x`, `surface_y` | integer | Top left corner of the captured area within the window's main surface, in logical pixels |
| `surface_width`, `surface_height` | integer | Size of the captured area, in logical pixels |
| `width`, `height` | integer | Size of the picture, in pixels |

To find the point on the surface for the centre of pixel (`px`, `py`) in the
picture, use `surface_x + (px + 0.5) * surface_width / width` and
`surface_y + (py + 0.5) * surface_height / height`.

This works for windows on hidden workspaces too. Fails with `not_found` if there
is no such window or it is not mapped.

```json
{"v":1,"id":9,"method":"query.window_capture","params":{"window_id":12}}
```

```json
{"v":1,"id":9,"seq":57,"ok":true,"result":{
  "window_id":12,
  "display":"/run/user/1000/wayland-1",
  "identifier":"3f2a9c51d07be84692ac04be71d5f038",
  "frame_id":27,
  "surface_x":0,"surface_y":0,"surface_width":800,"surface_height":600,
  "width":1200,"height":900}}
```

### `query.focus`

Tells which window, monitor and workspace are active.

No parameters. Command: `seasidectl focus`

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer or null | The window with the keyboard. Null if there is none, for example while a panel or launcher has it. |
| `output_id` | string or null | The active monitor |
| `workspace_id` | integer or null | The active workspace. For the scratchpad, see [Shared values](#shared-values). |

```json
{"v":1,"id":10,"method":"query.focus","params":{}}
```

```json
{"v":1,"id":10,"seq":57,"ok":true,"result":{
  "window_id":null,"output_id":"out-1","workspace_id":null,"workspace_name":"scratchpad"}}
```

### `query.night_light`

Tells whether night light is on and whether each monitor shows it.

No parameters. Command: `seasidectl night-light status`

| Field | Type | Meaning |
|---|---|---|
| `enabled` | boolean | Whether night light is on |
| `configured_enabled` | boolean | The saved value. Always the same as `enabled` at present. |
| `temperature_kelvin` | integer | The colour temperature, from 1000 (warm) to 10000 (cold) |
| `outputs` | array | One entry for each monitor |
| `outputs[].output_id` | string | The output ID |
| `outputs[].supported` | boolean or null | Whether the monitor can do it. Null if unknown, for example while it is off. |
| `outputs[].applied` | boolean | Whether it is in effect now |
| `outputs[].reason` | string or null | Why it is not in effect |

```json
{"v":1,"id":11,"method":"query.night_light","params":{}}
```

```json
{"v":1,"id":11,"seq":57,"ok":true,"result":{
  "configured_enabled":true,"enabled":true,"temperature_kelvin":4500,
  "outputs":[{"output_id":"out-1","supported":false,"applied":false,
    "reason":"no usable hardware gamma LUT"}]}}
```

### `query.adaptive_sync`

Tells the adaptive sync mode and whether each monitor uses it. With adaptive
sync, the monitor refreshes when a new frame is ready.

No parameters. Command: `seasidectl adaptive-sync status`

| Field | Type | Meaning |
|---|---|---|
| `mode` | string | `off`, `fullscreen` or `always` |
| `outputs` | array | One entry for each enabled monitor. Others are left out. |
| `outputs[].output_id` | string | The output ID |
| `outputs[].supported` | boolean or null | Whether the monitor can do it, or null if unknown |
| `outputs[].applied` | boolean | Whether it is in effect now |
| `outputs[].reason` | string or null | Why the monitor cannot use it |
| `outputs[].requested` | boolean | Whether the mode asks for it on this monitor now |
| `outputs[].pending` | boolean | Whether a change waits for the monitor's next frame |

```json
{"v":1,"id":12,"method":"query.adaptive_sync","params":{}}
```

```json
{"v":1,"id":12,"seq":57,"ok":true,"result":{
  "mode":"fullscreen",
  "outputs":[{"output_id":"out-1","supported":true,"applied":true,"reason":null,
    "requested":true,"pending":false}]}}
```

### `query.tearing`

Tells the tearing mode and whether each monitor tears now. Tearing shows a new
frame at once instead of waiting for the next refresh.

No parameters. Command: `seasidectl tearing status`

| Field | Type | Meaning |
|---|---|---|
| `mode` | string | `off`, `client` (when the app asks) or `always` |
| `outputs` | array | One entry for each monitor |
| `outputs[].output_id` | string | The output ID |
| `outputs[].supported` | boolean or null | Whether the monitor can do it, or null if unknown |
| `outputs[].applied` | boolean | Whether it tears now |
| `outputs[].source` | string or null | Why it tears: `client` (the app asked) or `forced` (the mode is `always`). Null if it does not. |
| `outputs[].reason` | string or null | Why the monitor cannot tear |

```json
{"v":1,"id":13,"method":"query.tearing","params":{}}
```

```json
{"v":1,"id":13,"seq":57,"ok":true,"result":{
  "mode":"client",
  "outputs":[{"output_id":"out-1","supported":true,"applied":true,"reason":null,
    "source":"client"}]}}
```

### `query.diagnostics`

Shows how frames reach each monitor, and the state of the [trace](#tracing). It
is meant for finding problems.

No parameters. Command: `seasidectl debug render`

| Field | Type | Meaning |
|---|---|---|
| `outputs` | array | One entry for each monitor |
| `outputs[].output_id` | string | The output ID |
| `outputs[].backend` | string or null | `drm` (a real monitor), `headless` (a virtual one) or null if off |
| `outputs[].renderer` | string or null | What draws the picture: `vulkan`, `gles2` or `pixman` (the processor) |
| `outputs[].frame_state` | string | `inactive` (off), `idle` (nothing to draw), `scheduled` (a frame is due) or `waiting_for_present` (a frame is on its way) |
| `outputs[].presentation_mode` | string | How the last frame was shown: `composed` (Seaside drew it), `scanout` (the app's own picture went straight to the monitor) or `unknown` |
| `outputs[].fallback_reasons` | array of strings | Why the frame was composed instead of scanned out. At most one at present. |
| `outputs[].committed_frames` | integer | Frames sent to the display hardware |
| `outputs[].presented_frames` | integer | Frames that reached the screen |
| `outputs[].discarded_frames` | integer | Frames that never reached the screen |
| `outputs[].last_presentation_ns` | string or null | Time of the last frame in nanoseconds, on the monotonic clock. A string, because the number can be too large for some languages. |
| `trace` | object | The same as `trace` in [`trace.start`](#tracestart) |

```json
{"v":1,"id":14,"method":"query.diagnostics","params":{}}
```

```json
{"v":1,"id":14,"seq":57,"ok":true,"result":{
  "outputs":[{
    "output_id":"out-1",
    "backend":"drm",
    "renderer":"vulkan",
    "frame_state":"idle",
    "presentation_mode":"composed",
    "fallback_reasons":["scene or buffer not eligible for scanout"],
    "committed_frames":18204,
    "presented_frames":18201,
    "discarded_frames":3,
    "last_presentation_ns":"5123456789012"}],
  "trace":{"state":"empty","entries":0,"bytes":0,"dropped_samples":0,"stop_reason":null}}}
```

## Actions

Actions change something. Unless a method says otherwise, the result has these
two fields:

| Field | Type | Meaning |
|---|---|---|
| `accepted` | boolean | Always true. A refused action is an error. |
| `changed` | boolean | False if everything was already as you asked |

Many actions take an optional `window_id`. Without it, they act on the window
with the keyboard, the one [`query.focus`](#queryfocus) names. They fail with:

- `no_target` if you gave no `window_id` and no window has the keyboard
- `not_found` if no window has the ID you gave
- `invalid_state` if the window is not mapped or cannot do this now. The methods
  below list the common reasons.

The events about a change can arrive before or after the reply.

### `action.focus`

Moves the focus to the nearest window in a direction on the active workspace.

| Parameter | Required | Value |
|---|---|---|
| `direction` | yes | `left`, `right`, `up` or `down` |

Command: `seasidectl focus DIR`

At the edge it continues from the other side, except to the left and right in
the scrolling layout. Fails with `no_target` if there is no window to move to.

```json
{"v":1,"id":20,"method":"action.focus","params":{"direction":"left"}}
```

```json
{"v":1,"id":20,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.cycle_focus_mru`

Focuses the visible window you used most recently before the current one.

No parameters.

Calling it again goes back, so it switches between two windows. Windows on
hidden workspaces do not count. Fails with `no_target` if there is no other
visible window.

```json
{"v":1,"id":21,"method":"action.cycle_focus_mru","params":{}}
```

```json
{"v":1,"id":21,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.workspace_select`

Shows a workspace on the monitor it belongs to and makes it active.

| Parameter | Required | Value |
|---|---|---|
| `workspace_id` | yes | integer from 1 to 10 |
| `output_id` | no | output ID of the monitor. Without it, the active monitor. |

Command: `seasidectl workspace N [--monitor OUTPUT_ID]`

Fails with `no_target` if there is no monitor, and with `not_found` if
`output_id` names no plugged-in monitor.

```json
{"v":1,"id":22,"method":"action.workspace_select","params":{"workspace_id":2}}
```

```json
{"v":1,"id":22,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.output_focus`

Makes a monitor active, so that its workspaces and windows get the keyboard.
Shortcuts can also go to the monitor in a direction or to the next one, with
`focus_monitor` in the [user guide](user-guide.md#workspaces-and-the-scratchpad).

| Parameter | Required | Value |
|---|---|---|
| `output_id` | yes | output ID |

Command: `seasidectl monitor focus OUTPUT_ID`

Fails with `not_found` if the monitor is not plugged in.

```json
{"v":1,"id":38,"method":"action.output_focus","params":{"output_id":"out-2"}}
```

```json
{"v":1,"id":38,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.scratchpad_toggle`

Shows the scratchpad on the active monitor, or hides it. If it is open on
another monitor, it moves to the active one.

No parameters. Command: `seasidectl scratchpad toggle`

Fails with `no_target` if there is no monitor.

```json
{"v":1,"id":23,"method":"action.scratchpad_toggle","params":{}}
```

```json
{"v":1,"id":23,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_focus`

Focuses a window, first showing its workspace or the scratchpad if hidden.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | yes | window ID |

Command: `seasidectl window focus ID`

This also takes the keyboard back from a panel, unless the panel asked for
exclusive keyboard use. Fails with `invalid_state` if the window is not mapped
or there is no monitor to show it on.

```json
{"v":1,"id":24,"method":"action.window_focus","params":{"window_id":12}}
```

```json
{"v":1,"id":24,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_to_workspace`

Moves a window and its dialogs to a workspace, shows that workspace and focuses
the window.

| Parameter | Required | Value |
|---|---|---|
| `workspace_id` | yes | integer from 1 to 10 |
| `window_id` | no | window ID. Without it, the window with the keyboard. |
| `output_id` | no | output ID of the monitor. Without it, the window's own monitor. |

Command: `seasidectl window to-workspace N [--monitor OUTPUT_ID]`

Fails with `invalid_state` for a dialog that is not in the scratchpad, because
it stays with its parent window, and if there is no monitor.

```json
{"v":1,"id":25,"method":"action.window_to_workspace","params":{"workspace_id":3,"window_id":12}}
```

```json
{"v":1,"id":25,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_to_output`

Moves a window and its dialogs to the workspace another monitor shows, makes
that monitor active and focuses the window.

| Parameter | Required | Value |
|---|---|---|
| `output_id` | yes | output ID |
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window to-monitor OUTPUT_ID`

Fails with `not_found` if the monitor is not plugged in, and with
`invalid_state` for a dialog, which stays with its parent window.

```json
{"v":1,"id":39,"method":"action.window_to_output","params":{"output_id":"out-2"}}
```

```json
{"v":1,"id":39,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_move_background`

Moves a window and its dialogs from one hidden workspace to another, without
changing what you see.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | yes | window ID |
| `workspace_id` | yes | integer from 1 to 10 |
| `output_id` | no | output ID of the monitor. Without it, the window's own monitor. |

Command: `seasidectl window move-background ID --workspace N [--monitor OUTPUT_ID]`

Fails with `invalid_state` if either workspace is visible on any monitor, or if
the window or one of its dialogs is pinned.

```json
{"v":1,"id":26,"method":"action.window_move_background","params":{"window_id":12,"workspace_id":5}}
```

```json
{"v":1,"id":26,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_to_scratchpad`

Moves a window and its dialogs to the scratchpad.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window to-scratchpad`

A pinned window is unpinned. If the scratchpad is hidden, the window disappears
from view until you open it.

```json
{"v":1,"id":27,"method":"action.window_to_scratchpad","params":{}}
```

```json
{"v":1,"id":27,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_toggle_tiling`

Switches a window between tiled and floating.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window toggle-tiling`

Fails with `invalid_state` for a dialog and for a pinned, fullscreen or
maximized window.

```json
{"v":1,"id":28,"method":"action.window_toggle_tiling","params":{"window_id":12}}
```

```json
{"v":1,"id":28,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_toggle_pin`

Pins a window, so it stays visible on every workspace of its monitor, or unpins
it.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window toggle-pin`

Fails with `invalid_state` for a dialog and for a window in the scratchpad.

```json
{"v":1,"id":29,"method":"action.window_toggle_pin","params":{"window_id":12}}
```

```json
{"v":1,"id":29,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_toggle_always_on_top`

Keeps a window above the others, or stops doing so.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window toggle-always-on-top [ID]`

```json
{"v":1,"id":30,"method":"action.window_toggle_always_on_top","params":{"window_id":12}}
```

```json
{"v":1,"id":30,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_toggle_maximize`

Maximizes a window, or restores it.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window toggle-maximize`

```json
{"v":1,"id":31,"method":"action.window_toggle_maximize","params":{"window_id":12}}
```

```json
{"v":1,"id":31,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_toggle_fullscreen`

Makes a window fullscreen, or restores it.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window toggle-fullscreen`

```json
{"v":1,"id":32,"method":"action.window_toggle_fullscreen","params":{"window_id":12}}
```

```json
{"v":1,"id":32,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_close`

Asks an app to close a window, like the close button.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window close`

The app decides, and may ask whether to save first. That is why `changed` is
always false. To learn that the window has closed, wait for
[`window.unmapped`](#windowunmapped) or [`window.destroyed`](#windowdestroyed).

```json
{"v":1,"id":33,"method":"action.window_close","params":{"window_id":12}}
```

```json
{"v":1,"id":33,"seq":57,"ok":true,"result":{"accepted":true,"changed":false}}
```

### `action.window_move`

Moves a tiled window one place in a direction, or a floating window by 32
logical pixels.

| Parameter | Required | Value |
|---|---|---|
| `direction` | yes | `left`, `right`, `up` or `down` |
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window move DIR`

Fails with `invalid_state` if a tiled window has nowhere to go, and for a
fullscreen or maximized window.

```json
{"v":1,"id":34,"method":"action.window_move","params":{"direction":"right","window_id":12}}
```

```json
{"v":1,"id":34,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_swap`

Swaps a tiled window with its neighbour in a direction.

| Parameter | Required | Value |
|---|---|---|
| `direction` | yes | `left`, `right`, `up` or `down` |
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window swap DIR`

Fails with `invalid_state` if the window is not tiled, not visible, or has no
neighbour there.

```json
{"v":1,"id":35,"method":"action.window_swap","params":{"direction":"right","window_id":12}}
```

```json
{"v":1,"id":35,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.window_resize`

Makes a window larger or smaller.

| Parameter | Required | Value |
|---|---|---|
| `direction` | yes | `left`, `right`, `up` or `down` |
| `delta` | no | integer from 1 to 2147483647, in logical pixels. Without it, 32. |
| `window_id` | no | window ID. Without it, the window with the keyboard. |

Command: `seasidectl window resize DIR [N]`

`right` and `down` make a floating window wider and taller, `left` and `up`
narrower and shorter. For a tiled window, the edge it shares with its neighbour
moves in that direction. In the scrolling layout, `left` and `right` make the
column narrower and wider, and `up` and `down` are not possible. Fails with
`invalid_state` for a fullscreen or maximized window and for a tile that cannot
be resized that way.

```json
{"v":1,"id":36,"method":"action.window_resize","params":{"direction":"right","delta":64,"window_id":12}}
```

```json
{"v":1,"id":36,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

### `action.launch_workspace`

Starts a Wayland app so that its windows open on a hidden workspace.

| Parameter | Required | Value |
|---|---|---|
| `workspace_id` | yes | integer from 1 to 10 |
| `output_id` | no | output ID of the monitor. Without it, the active monitor. |
| `argv` | yes | array of strings: the program and its arguments. No shell is involved. The program must not be empty, and no string may contain a NUL byte. |

Command: `seasidectl launch --workspace N [--monitor OUTPUT_ID] -- PROGRAM [ARGUMENT...]`

| Field | Type | Meaning |
|---|---|---|
| `accepted` | boolean | Always true |
| `workspace_id` | integer | The workspace you asked for |
| `output_id` | string | The monitor it belongs to |
| `pid` | integer | The process ID of the program |
| `window_id` | integer | The first window it opened |

The reply comes when the first window opens, or after 8 seconds without one. The
app gets its own Wayland connection, and neither `WAYLAND_DISPLAY` nor
`SEASIDE_SOCKET`. Use a program that opens its own window. One that hands over
to an instance that is already running does not work. The user guide has [more
about this](user-guide.md#control-the-session).

| Code | Meaning |
|---|---|
| `workspace_visible` | The workspace is on a monitor, or came into view before the window opened |
| `unsupported_launch` | No window opened on the app's own connection, or the program is `footclient` |
| `launch_failed` | The program could not be started. The message has the system error. |

```json
{"v":1,"id":37,"method":"action.launch_workspace","params":{"workspace_id":5,"argv":["foot","--title=build"]}}
```

```json
{"v":1,"id":37,"seq":57,"ok":true,"result":{"accepted":true,"workspace_id":5,"output_id":"out-1","pid":4711,"window_id":13}}
```

### `action.night_light_set`

Turns night light on or off and saves the choice.

| Parameter | Required | Value |
|---|---|---|
| `enabled` | yes | boolean |

Command: `seasidectl night-light on` or `off`

The result also has `revision`, and the errors are those of
[`action.settings_update`](#actionsettings_update). To toggle, use that method.

```json
{"v":1,"id":38,"method":"action.night_light_set","params":{"enabled":true}}
```

```json
{"v":1,"id":38,"seq":57,"ok":true,"result":{"accepted":true,"changed":true,"revision":5}}
```

### `action.settings_update`

Changes one setting, saves it to the user's configuration file and applies it.

| Parameter | Required | Value |
|---|---|---|
| `setting` | yes | string: a name from the table below |
| `value` | yes | the new value, see below. It must be present even if it is null. |
| `chord` | no | string: the shortcut to change, such as `Super+N`. Only for `keybinds`. |
| `revision` | no | integer from 0 to 9007199254740991: the `revision` you read earlier. The update fails if the settings have changed since. |

Command: `seasidectl settings set SETTING VALUE`, and for shortcuts
`seasidectl keybind`

| Field | Type | Meaning |
|---|---|---|
| `accepted` | boolean | Always true |
| `changed` | boolean | Whether the file was changed |
| `revision` | integer | The revision now in effect |

| Setting | Value |
|---|---|
| `keybinds` | with `chord`: an action as a string, or null to remove the shortcut. Without `chord`: null, which restores the built-in shortcuts. |
| `night_light.enabled` | boolean, or `toggle` |
| `night_light.temperature_kelvin` | integer from 1000 to 10000 |
| `power.profile` | `saver`, `balanced`, `performance`, or null to leave the profile alone |
| `idle.display_off_after_minutes` | integer from 0 (never) to 1440 |
| `window.allow_edge_drag` | boolean |
| `window.float_fixed_size` | boolean: whether new windows that cannot change size open floating |
| `clipboard.history` | boolean |
| `render.adaptive_sync` | `off`, `fullscreen`, `always` or `toggle` |
| `render.tearing` | `off`, `client`, `always` or `toggle` |
| `render.overlays_over_fullscreen` | boolean: whether the `overlay` layer stays visible above fullscreen windows |
| `cursor.theme` | the name of a cursor theme, or `auto` |
| `cursor.size` | integer from 8 to 128, or `auto` |

The reply comes when the new configuration is in effect. `revision` in the
result is the new revision. `changed` is false if the file already said so.

| Code | Meaning |
|---|---|
| `settings_conflict` | The settings have a newer `revision`, the file changed at the same time, or the active configuration is not a valid user file. Read `query.settings` again. If `query.config` has an `error`, fix the file first. |
| `settings_busy` | 8 changes are already waiting |
| `settings_write_failed` | The file could not be written |
| `settings_apply_timeout` | The change was saved, but did not take effect within 4 seconds |
| `config_rejected` | The change was saved, but the session could not apply the configuration |

```json
{"v":1,"id":39,"method":"action.settings_update","params":{"setting":"keybinds","chord":"Super+N","value":"night_light toggle","revision":5}}
```

```json
{"v":1,"id":39,"seq":57,"ok":true,"result":{"accepted":true,"changed":true,"revision":6}}
```

### `action.exit`

Ends the session.

No parameters. Command: `seasidectl exit`

All windows close. The reply is still sent, then the connection closes.
`changed` is false if the session was already ending.

```json
{"v":1,"id":40,"method":"action.exit","params":{}}
```

```json
{"v":1,"id":40,"seq":57,"ok":true,"result":{"accepted":true,"changed":true}}
```

## Automation

These methods type and click in a hidden window without touching your own
keyboard, pointer, focus or clipboard. The window can be a native Wayland or an
X11 one. How apps behave, and what does not work, is described under
[Background input](user-guide.md#background-input) in the user guide.

The steps are:

1. Call `automation.open` with the window. From then on, the app has a second,
   private keyboard and pointer.
2. Repeat `automation.status` until `state` is `ready`. This takes up to 2
   seconds.
3. Call [`query.window_capture`](#querywindow_capture) for the `frame_id`, and
   take a picture of the window if you need to see it.
4. Send input with that `frame_id`. If the window has changed its size since,
   you get `stale_frame`. Then repeat step 3.
5. Call `automation.cancel`, or close the connection.

Keep the connection open between the steps. The private keyboard and pointer
belong to the connection and are gone when it closes. A connection can automate
one window and its dialogs at a time.

`x` and `y` are logical pixels on the window's main surface, the same units as
`surface_x` and `surface_y` in `query.window_capture`. They can have a fraction
and must be smaller than 2147483647 in either direction.

The `state` in `automation.status` is one of these. All but `ready` are also the
error codes you get if you send input in that state.

| State | Meaning |
|---|---|
| `ready` | You can send input |
| `awaiting_devices` | The app has not picked up the private keyboard and pointer yet |
| `paused` | The window is visible, or your own keyboard or pointer is in the same app. Held keys and buttons are released. It continues by itself when that ends. |
| `target_lost` | The window has closed. Cancel, and open another. |
| `unsupported_client` | The app did not pick up the private keyboard and pointer within 2 seconds, or gave them up. It cannot be automated. |

Every method except `automation.open` fails with `not_found` if this connection
has nothing open. The input methods can also fail with:

| Code | Meaning |
|---|---|
| `invalid_target` | The `window_id` is not the opened window or one of its dialogs, or it is not mapped |
| `stale_frame` | The `frame_id` is not the current one of that window |
| `outside_target` | There is nothing at that point that takes input |
| `input_held` | A key or button is held down in another window or another part of the window. Release it first. |
| `invalid_state` | A key or button is pressed twice, or released without being pressed |
| `busy` | The app does not keep up. Seaside has waited 2 seconds and sent nothing. |

### `automation.open`

Gives an app a private keyboard and pointer for one of its windows.

| Parameter | Required | Value |
|---|---|---|
| `window_id` | yes | window ID |

| Field | Type | Meaning |
|---|---|---|
| `state` | string | Always `awaiting_devices` |
| `window_id` | integer | The window ID |

| Code | Meaning |
|---|---|
| `not_found` | No mapped window has that ID |
| `paused` | The window is visible, or your own keyboard or pointer is in the same app |
| `already_open` | This connection has a window open already, or another connection automates the same app. All X11 windows count as one app. |
| `unsupported_client` | The window is not an ordinary app window |
| `busy` | The app does not keep up |

```json
{"v":1,"id":41,"method":"automation.open","params":{"window_id":12}}
```

```json
{"v":1,"id":41,"seq":57,"ok":true,"result":{"state":"awaiting_devices","window_id":12}}
```

### `automation.status`

Tells whether the opened window can take input now.

No parameters.

| Field | Type | Meaning |
|---|---|---|
| `state` | string | See the table above |
| `window_id` | integer | The opened window |

```json
{"v":1,"id":42,"method":"automation.status","params":{}}
```

```json
{"v":1,"id":42,"seq":57,"ok":true,"result":{"state":"ready","window_id":12}}
```

### `automation.move`

Moves the private pointer.

| Parameter | Required | Value |
|---|---|---|
| `frame_id` | yes | integer from 1 to 9007199254740991, from `query.window_capture` for the same window |
| `x` | yes | number: logical pixels from the left |
| `y` | yes | number: logical pixels from the top |
| `relative` | no | boolean. If true, `x` and `y` are how far to move, each at most 100000 in either direction. Without it, false. |
| `window_id` | no | window ID of a dialog of the opened window. Without it, the opened window. |

| Field | Type | Meaning |
|---|---|---|
| `sent` | boolean | Always true |

Use `relative` for games that capture the pointer to turn a camera. The app gets
the full distance, while the pointer itself stops at the edge of the window. If
the pointer is not in the window yet, it starts from the centre.

```json
{"v":1,"id":43,"method":"automation.move","params":{"frame_id":27,"x":120,"y":-15,"relative":true}}
```

```json
{"v":1,"id":43,"seq":57,"ok":true,"result":{"sent":true}}
```

### `automation.click`

Moves the private pointer to a point, then presses and releases a button there.

| Parameter | Required | Value |
|---|---|---|
| `frame_id` | yes | integer from 1 to 9007199254740991, from `query.window_capture` for the same window |
| `x` | yes | number: logical pixels from the left |
| `y` | yes | number: logical pixels from the top |
| `button` | yes | integer from 272 to 279: 272 left, 273 right, 274 middle, 275 side, 276 extra, 277 forward, 278 back, 279 task |
| `window_id` | no | window ID of a dialog of the opened window. Without it, the opened window. |

| Field | Type | Meaning |
|---|---|---|
| `sent` | boolean | Always true |

A click also gives the window the private keyboard. Fails with `invalid_state`
while a button is held.

```json
{"v":1,"id":44,"method":"automation.click","params":{"frame_id":27,"x":18.5,"y":42.5,"button":272}}
```

```json
{"v":1,"id":44,"seq":57,"ok":true,"result":{"sent":true}}
```

### `automation.button`

Moves the private pointer to a point, then presses or releases a button there.
Use it to drag.

| Parameter | Required | Value |
|---|---|---|
| `frame_id` | yes | integer from 1 to 9007199254740991, from `query.window_capture` for the same window |
| `x` | yes | number: logical pixels from the left |
| `y` | yes | number: logical pixels from the top |
| `button` | yes | integer from 272 to 279: 272 left, 273 right, 274 middle, 275 side, 276 extra, 277 forward, 278 back, 279 task |
| `pressed` | yes | boolean: true to press, false to release |
| `window_id` | no | window ID of a dialog of the opened window. Without it, the opened window. |

| Field | Type | Meaning |
|---|---|---|
| `sent` | boolean | Always true |

This also gives the window the private keyboard.

```json
{"v":1,"id":45,"method":"automation.button","params":{"frame_id":27,"x":18.5,"y":42.5,"button":272,"pressed":true}}
```

```json
{"v":1,"id":45,"seq":57,"ok":true,"result":{"sent":true}}
```

### `automation.scroll`

Moves the private pointer to a point, then turns the wheel there.

| Parameter | Required | Value |
|---|---|---|
| `frame_id` | yes | integer from 1 to 9007199254740991, from `query.window_capture` for the same window |
| `x` | yes | number: logical pixels from the left |
| `y` | yes | number: logical pixels from the top |
| `axis` | yes | `vertical` or `horizontal` |
| `steps` | yes | integer from 1 to 30 to scroll down or right, or from -30 to -1 to scroll up or left. One step is one click of the wheel. |
| `window_id` | no | window ID of a dialog of the opened window. Without it, the opened window. |

| Field | Type | Meaning |
|---|---|---|
| `sent` | boolean | Always true |

```json
{"v":1,"id":46,"method":"automation.scroll","params":{"frame_id":27,"x":200,"y":300,"axis":"vertical","steps":3}}
```

```json
{"v":1,"id":46,"seq":57,"ok":true,"result":{"sent":true}}
```

### `automation.key`

Presses or releases a key on the private keyboard.

| Parameter | Required | Value |
|---|---|---|
| `frame_id` | yes | integer from 1 to 9007199254740991, from `query.window_capture` for the same window |
| `keycode` | yes | integer from 1 to 767: the Linux key code, such as 30 for A or 28 for Enter. See `linux/input-event-codes.h`. |
| `pressed` | yes | boolean: true to press, false to release |
| `window_id` | no | window ID of a dialog of the opened window. Without it, the opened window. |

| Field | Type | Meaning |
|---|---|---|
| `sent` | boolean | Always true |

The code names a place on the keyboard, not a letter. A native Wayland app sees
the default layout, normally US, and an X11 app sees yours. Send each key twice,
once to press and once to release. Held keys do not repeat in native Wayland
apps. For Shift+A, press 42, press 30, release 30 and release 42. Fails with
`invalid_args` if the keyboard has no such key.

```json
{"v":1,"id":47,"method":"automation.key","params":{"frame_id":27,"keycode":30,"pressed":true}}
```

```json
{"v":1,"id":47,"seq":57,"ok":true,"result":{"sent":true}}
```

### `automation.cancel`

Releases all keys and buttons and takes the private keyboard and pointer away
again.

No parameters.

| Field | Type | Meaning |
|---|---|---|
| `cancelled` | boolean | Always true |

```json
{"v":1,"id":48,"method":"automation.cancel","params":{}}
```

```json
{"v":1,"id":48,"seq":57,"ok":true,"result":{"cancelled":true}}
```

## Tracing

A trace records when each frame was sent to the display and when it appeared.
Use it to find stutter. It stops by itself after 60 seconds, 20,000 entries or
16 MiB.

### `trace.start`

Starts a new trace and forgets the last one.

No parameters. Command: `seasidectl trace start`

| Field | Type | Meaning |
|---|---|---|
| `trace.state` | string | `running`, `stopped`, or `empty` if there is no trace |
| `trace.entries` | integer | Entries recorded so far |
| `trace.bytes` | integer | Their size, which is the size of the exported file |
| `trace.dropped_samples` | integer | Entries that could not be recorded |
| `trace.stop_reason` | string or null | Why it stopped: `requested`, `time`, `entries` or `bytes`. Null if it has not. |

Fails with `trace_already_running` if a trace is running. To see the state
later, use [`query.diagnostics`](#querydiagnostics).

```json
{"v":1,"id":49,"method":"trace.start","params":{}}
```

```json
{"v":1,"id":49,"seq":57,"ok":true,"result":{"trace":{
  "state":"running","entries":0,"bytes":0,"dropped_samples":0,"stop_reason":null}}}
```

### `trace.stop`

Stops the trace and keeps it for `trace.export`.

No parameters. Command: `seasidectl trace stop`

| Field | Type | Meaning |
|---|---|---|
| `trace` | object | The same as in `trace.start` |

Fails with `trace_not_running` if no trace is running.

```json
{"v":1,"id":50,"method":"trace.stop","params":{}}
```

```json
{"v":1,"id":50,"seq":57,"ok":true,"result":{"trace":{
  "state":"stopped","entries":812,"bytes":214033,"dropped_samples":0,"stop_reason":"requested"}}}
```

### `trace.export`

Saves the stopped trace to a new file that only you can read.

No parameters. Command: `seasidectl trace export`

| Field | Type | Meaning |
|---|---|---|
| `path` | string | The new file, in `$XDG_STATE_HOME/seaside/traces` or `~/.local/state/seaside/traces` |

Fails with `invalid_state` while the trace is running, and with
`trace_not_running` if there is none.

The file has one JSON object on each line:

| Field | Type | Meaning |
|---|---|---|
| `event` | string | `commit` (a frame was sent to the display hardware) or `present` (the hardware reported on it) |
| `output_id` | string | The monitor |
| `commit_seq` | integer or null | Number of the frame. A `commit` and its `present` have the same one. |
| `succeeded` | boolean | Whether the frame was accepted, or shown |
| `presentation_mode` | string or null | `composed` or `scanout`, as in `query.diagnostics` |
| `tearing` | boolean | Whether it was sent without waiting for the refresh |
| `reused` | boolean | Whether the previous picture was sent again unchanged |
| `presentation_ns` | string or null | When the frame appeared, in nanoseconds on the monotonic clock |
| `observed_ns` | string | When Seaside recorded the entry, on the same clock |

```json
{"v":1,"id":51,"method":"trace.export","params":{}}
```

```json
{"v":1,"id":51,"seq":57,"ok":true,"result":{
  "path":"/home/sam/.local/state/seaside/traces/trace-912-5123456789012-1.jsonl"}}
```

## Events

Events report changes to every connection that has subscribed. A new subscriber
gets no events for what already exists, so
[query it after subscribing](#follow-changes-without-missing-any).

### `events.subscribe`

Starts sending events on this connection, until it closes.

| Parameter | Required | Value |
|---|---|---|
| `events` | no | array of event names, at least one. Without it, all events are sent. |

Command: `seasidectl events [NAME...]` prints events until you stop it.

| Field | Type | Meaning |
|---|---|---|
| `subscribed` | boolean | Always true |

Name only the events you need, and Seaside does not wake your program for the
others. A name that does not exist fails with `invalid_args`. Subscribing again
on the same connection replaces the earlier choice.

`seq` counts every event, also those you did not ask for. A gap between two
numbers is normal and does not mean that something was lost.

The reply comes before the first event. You can keep sending requests on the
same connection. Replies and events are then mixed, so look at each line: events
have an `event` field and replies have an `id`.

```json
{"v":1,"id":51,"method":"events.subscribe","params":{"events":["window.focused","workspace.changed"]}}
```

```json
{"v":1,"id":51,"seq":57,"ok":true,"result":{"subscribed":true}}
```

### `window.mapped`

A window has appeared, possibly on a hidden workspace.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| all others | | The whole row of the window in [`query.windows`](#querywindows), without `id` |

The same window can appear and disappear several times.

```json
{"v":1,"event":"window.mapped","seq":58,"data":{
  "window_id":13,
  "title":"build",
  "app_id":"foot",
  "icon_name":null,
  "has_icon_bitmap":false,
  "workspace_id":2,
  "output_id":"out-1",
  "identifier":"a81c5d2e90f3476bb1d0e6427fc83915",
  "sandbox":null,
  "mapped":true,
  "floating":false,
  "fullscreen":false,
  "maximized":false,
  "pinned":false,
  "always_on_top":false,
  "attention":false,
  "last_focused":null}}
```

### `window.unmapped`

A window has disappeared. The app may show it again.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| `workspace_id` | integer or null | The window's workspace. For the scratchpad, see [Shared values](#shared-values). |

Its other fields, such as `title` and `fullscreen`, no longer count from here
on. If the window appears again, `window.mapped` brings all of them.

If the window has closed, `window.destroyed` follows.

```json
{"v":1,"event":"window.unmapped","seq":59,"data":{"window_id":13,"workspace_id":2}}
```

### `window.destroyed`

A window is gone for good. Its ID will not be used again.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |

This can also arrive for a window that never appeared.

```json
{"v":1,"event":"window.destroyed","seq":60,"data":{"window_id":13}}
```

### `window.changed`

A window has moved to another workspace, or one of its states has changed.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| `workspace_id` | integer or null | The window's workspace. For the scratchpad, see [Shared values](#shared-values). |
| `output_id` | string or null | As in [`query.windows`](#querywindows) |
| `mapped` | boolean | As in [`query.windows`](#querywindows) |
| `floating` | boolean | As in [`query.windows`](#querywindows) |
| `fullscreen` | boolean | As in [`query.windows`](#querywindows) |
| `maximized` | boolean | As in [`query.windows`](#querywindows) |
| `pinned` | boolean | As in [`query.windows`](#querywindows) |
| `always_on_top` | boolean | As in [`query.windows`](#querywindows) |
| `attention` | boolean | As in [`query.windows`](#querywindows) |

All fields are always present, not only the changed ones. A new title or icon is
reported by [`window.metadata_changed`](#windowmetadata_changed).

```json
{"v":1,"event":"window.changed","seq":61,"data":{
  "window_id":12,"workspace_id":3,"output_id":"out-1","mapped":true,"floating":true,"fullscreen":false,
  "maximized":false,"pinned":false,"always_on_top":false,"attention":false}}
```

### `window.metadata_changed`

A window has a new title, app name or icon.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| `title` | string | As in [`query.windows`](#querywindows) |
| `app_id` | string | As in [`query.windows`](#querywindows) |
| `icon_name` | string or null | As in [`query.windows`](#querywindows) |
| `has_icon_bitmap` | boolean | As in [`query.windows`](#querywindows). If it is true, ask for [`query.window_icon`](#querywindow_icon) again, because the picture may be new. |

All fields are always present. This is only sent while the window is mapped.

Some apps change their title many times a second. The first change is reported
at once, and then at most ten a second for each window. The last one is always
reported.

```json
{"v":1,"event":"window.metadata_changed","seq":62,"data":{
  "window_id":12,"title":"notes.txt (changed)","app_id":"org.example.Editor",
  "icon_name":null,"has_icon_bitmap":false}}
```

### `window.focused`

The window with the keyboard, the active monitor or the active workspace has
changed.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer or null | The window with the keyboard, or null if there is none |
| `output_id` | string or null | The active monitor |
| `workspace_id` | integer or null | The active workspace. For the scratchpad, see [Shared values](#shared-values). |

The fields are those of [`query.focus`](#queryfocus).

```json
{"v":1,"event":"window.focused","seq":63,"data":{"window_id":12,"output_id":"out-1","workspace_id":3}}
```

### `window.attention`

An app has asked for attention for one of its windows, for example because a
message arrived.

| Field | Type | Meaning |
|---|---|---|
| `window_id` | integer | The window ID |
| `workspace_id` | integer or null | The window's workspace. For the scratchpad, see [Shared values](#shared-values). |

This is sent for each request, but not if the window has the keyboard already.
The first request also sets the window's `attention` state, which
`window.changed` reports. It is cleared when the window gets the keyboard or is
unmapped.

```json
{"v":1,"event":"window.attention","seq":64,"data":{"window_id":13,"workspace_id":4}}
```

### `workspace.changed`

A workspace or the scratchpad was shown or hidden, or its monitor was plugged
in or out.

| Field | Type | Meaning |
|---|---|---|
| `workspace_id` | integer or null | The workspace. For the scratchpad, see [Shared values](#shared-values). |
| `owner_output_id` | string or null | As in [`query.workspaces`](#queryworkspaces). Null for the scratchpad. |
| `output_id` | string or null | As in [`query.workspaces`](#queryworkspaces) |
| `visible` | boolean | Whether it is on a monitor now |

Switching workspaces sends two of these, one for the old workspace and one for
the new. Which workspace is active is in `window.focused`.

```json
{"v":1,"event":"workspace.changed","seq":65,"data":{"workspace_id":3,"owner_output_id":"out-1","output_id":"out-1","visible":true}}
```

### `output.changed`

A monitor was plugged in or out, went to sleep or woke up, or its settings
changed.

| Field | Type | Meaning |
|---|---|---|
| `output_id` | string | The output ID |
| `connected` | boolean | Whether it is plugged in |
| `enabled` | boolean | Whether Seaside uses it |
| `primary` | boolean | Whether it is the primary monitor |
| `power_state` | string | `awake`, `asleep` or `disabled` |

This is also sent when the position, mode, scale, rotation, port or adaptive
sync state changes. Those are not in the event, so ask for
[`query.outputs`](#queryoutputs).

```json
{"v":1,"event":"output.changed","seq":66,"data":{
  "output_id":"out-1","connected":true,"enabled":true,"primary":true,"power_state":"awake"}}
```

### `session.lock_changed`

A lock screen has started, has locked the session, has crashed or has unlocked
the session.

| Field | Type | Meaning |
|---|---|---|
| `locked` | boolean | As in [`query.status`](#querystatus) |
| `lock_screen` | boolean | As in `query.status` |

When a lock screen starts, the desktop disappears at once, and `lock_screen`
becomes true. `locked` follows as soon as every monitor has shown that, usually
within a few hundredths of a second.

```json
{"v":1,"event":"session.lock_changed","seq":67,"data":{"locked":true,"lock_screen":true}}
```

### `settings.changed`

A new configuration is in effect.

| Field | Type | Meaning |
|---|---|---|
| `revision` | integer | The new revision |

This is sent for changes through the socket and for edits to the file. Ask for
[`query.settings`](#querysettings) to see the new values.

```json
{"v":1,"event":"settings.changed","seq":67,"data":{"revision":6}}
```

### `settings.effective_changed`

The effect of a setting has changed, for example because another program
switched the power profile.

| Field | Type | Meaning |
|---|---|---|
| `setting` | string | `power.profile`, `applications.default_browser` or `applications.open_with` |
| `status` | object | The new `power`, `applications.default_browser` or `applications.open_with` from [`query.settings`](#querysettings) |

The two `applications` events are also sent after every `settings.changed`, once
the default apps have been checked, even if nothing is different.

```json
{"v":1,"event":"settings.effective_changed","seq":68,"data":{
  "setting":"power.profile",
  "status":{"requested":"balanced","effective":"saver",
    "available":["saver","balanced","performance"],"state":"changed-externally"}}}
```

### `config.error`

The configuration file was changed, but it has an error. The previous
configuration stays in effect.

| Field | Type | Meaning |
|---|---|---|
| `path` | string | The file |
| `message` | string | What is wrong |
| `line` | integer or null | The line in the file, counted from 1 |

[`query.config`](#queryconfig) also names the setting.

```json
{"v":1,"event":"config.error","seq":69,"data":{
  "path":"/home/sam/.config/seaside/config.toml","message":"Expected an integer","line":14}}
```

### `config.recovered`

The configuration file is valid again after a `config.error`.

| Field | Type | Meaning |
|---|---|---|
| `source` | string | Always `user` |

`settings.changed` follows.

```json
{"v":1,"event":"config.recovered","seq":70,"data":{"source":"user"}}
```

### `integration.failed`

A service that Seaside works with is not available.

| Field | Type | Meaning |
|---|---|---|
| `name` | string | The integration, as in [`query.status`](#querystatus) |
| `message` | string | The reason, one of those listed in `query.status` |

```json
{"v":1,"event":"integration.failed","seq":71,"data":{"name":"pipewire","message":"disconnected"}}
```

### `integration.recovered`

A service is available again after an `integration.failed`.

| Field | Type | Meaning |
|---|---|---|
| `name` | string | The integration |

```json
{"v":1,"event":"integration.recovered","seq":72,"data":{"name":"pipewire"}}
```

### `colors.changed`

The colors from the wallpaper have changed, because the wallpaper, the color
scheme or `[colors]` changed. The files in `directory` are rewritten shortly
after.

| Field | Type | Meaning |
|---|---|---|
| all | | The whole result of [`query.colors`](#querycolors) |

```json
{"v":1,"event":"colors.changed","seq":73,"data":{
  "enabled":true,"directory":"/home/sam/.cache/seaside/colors","version":1,
  "wallpaper":"/home/sam/Pictures/beach.jpg","scheme":"dark",
  "colors":{"accent":"#d9821e","...":"..."},"dark":{"...":"..."},"light":{"...":"..."},
  "extracted":[{"color":"#348d7b","weight":0.261}]}}
```
