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
