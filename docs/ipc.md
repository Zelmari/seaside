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

`seasidectl` prints the same line, so it is a quick way to see what a reply looks
like. This query is `seasidectl focus`.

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
| `seq` | integer | Number of the last event sent before this reply. See [below](#follow-changes-without-missing-any). |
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
| `seq` | integer | Number of this event. Each event is one higher than the last. |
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
        message = {"v": 1, "id": self.last_id, "method": method, "params": params}
        self.socket.sendall(json.dumps(message).encode() + b"\n")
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
    print([row["title"] for row in windows.values() if row["mapped"]], flush=True)


seaside = Seaside()
seaside.request("events.subscribe")
reply = seaside.request("query.windows")
windows = {row["id"]: row for row in reply["result"]["windows"]}
show(windows)

while True:
    event = seaside.next_event()
    if event["seq"] <= reply["seq"]:
        continue  # the query already included this change
    name, data = event["event"], event["data"]
    if name == "window.mapped":
        # A window opened. Ask for the list again to get its title.
        reply = seaside.request("query.windows")
        windows = {row["id"]: row for row in reply["result"]["windows"]}
    elif name == "window.unmapped" and data["window_id"] in windows:
        windows[data["window_id"]]["mapped"] = False
    elif name == "window.destroyed":
        windows.pop(data["window_id"], None)
    else:
        continue
    show(windows)
```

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

**Workspaces** are numbered from 1 to 10. The scratchpad has no number. Where a
result or event names a workspace, it has one of these two forms:

- a numbered workspace: `"workspace_id": 3`
- the scratchpad: `"workspace_id": null, "workspace_name": "scratchpad"`

If there is no workspace at all, `workspace_id` is null and `workspace_name` is
missing.

**Positions and sizes** are in logical pixels, which are the pixels of the
screen divided by the monitor's scale. Fields that differ say so.

**A window is mapped** while it has something to show, also on a hidden
workspace. An app can create a window before it is mapped and keep it after.

**`reason` and `message`** are short texts for people. Show them, but do not
make decisions from them, unless this page lists their values.

## Queries

Queries read the state and change nothing. They work from the moment the socket
exists until the session has ended.

### `query.status`

Tells whether the session is ready, which configuration is active, and how the
services around it are doing.

No parameters. Command: `seasidectl status`

| Field | Type | Meaning |
|---|---|---|
| `ready` | boolean | Whether actions are accepted |
| `phase` | string | `starting`, `ready` or `stopping` |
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
`effective`, the PipeWire name of the device in use or null, and `state`: `auto`,
`checking`, `device-unavailable`, `applied` or `pending`.

```json
{"v":1,"id":1,"method":"query.status","params":{}}
```

```json
{"v":1,"id":1,"seq":57,"ok":true,"result":{
  "ready":true,
  "phase":"ready",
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
| `window` | object | `allow_edge_drag`, a boolean |
| `clipboard` | object | `history`, a boolean |
| `render` | object | `tearing` is the mode, as in [`query.tearing`](#querytearing). `adaptive_sync` is the whole result of [`query.adaptive_sync`](#queryadaptive_sync). |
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
is null. Both have `requested` (the configured value or `auto`), `effective` (the
value in use) and `source` (`config`, `environment`, `user-default` or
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
  "window":{"allow_edge_drag":true},
  "clipboard":{"history":false},
  "render":{"tearing":"client",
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

Lists the ten workspaces and the scratchpad.

No parameters. Command: `seasidectl workspaces`

| Field | Type | Meaning |
|---|---|---|
| `workspaces` | array | Workspaces 1 to 10, in order |
| `workspaces[].id` | integer | The number of the workspace |
| `workspaces[].owner_output_id` | string or null | The monitor the workspace belongs to. It stays the same while that monitor is missing. |
| `workspaces[].output_id` | string or null | The monitor that shows the workspace, or would show it. Null if there is no monitor. |
| `workspaces[].visible` | boolean | Whether it is on a monitor now |
| `workspaces[].focused` | boolean | Whether it is the active workspace |
| `scratchpad` | object | `name` is `scratchpad`. `visible` and `focused` are as above. `output_id` is the monitor that shows it, or null while it is hidden. |

```json
{"v":1,"id":6,"method":"query.workspaces","params":{}}
```

This reply is shortened to two of the ten workspaces.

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
| `windows[].mapped` | boolean | Whether the window has something to show |
| `windows[].floating` | boolean | Whether it is outside the tiling layout |
| `windows[].fullscreen` | boolean | Whether it is fullscreen |
| `windows[].maximized` | boolean | Whether it is maximized |
| `windows[].pinned` | boolean | Whether it stays visible on every workspace of its monitor |
| `windows[].always_on_top` | boolean | Whether it stays above other windows |
| `windows[].attention` | boolean | Whether the app asked for attention and you have not looked yet |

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
  "mapped":true,
  "floating":false,
  "fullscreen":false,
  "maximized":false,
  "pinned":false,
  "always_on_top":false,
  "attention":false}]}}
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

Use the named icon if your icon theme has it, and the picture otherwise. Both are
null if the app supplied neither. Fails with `not_found` if there is no such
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
| `identifier` | string | The window's ID in the `ext_foreign_toplevel_list_v1` protocol |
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
