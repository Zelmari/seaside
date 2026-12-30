#!/usr/bin/env python3
"""Check CLI wire mapping, discovery, JSON output, and errors over Unix sockets."""

import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import zlib


def exchange(binary, listener, env, args, response, event=None):
    command = [binary, *args]
    with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as cli:
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(2)
                with peer.makefile("rb") as requests:
                    request = json.loads(requests.readline(65536))
                payloads = [response]
                if event is not None:
                    payloads.append(event)
                peer.sendall(b"".join(json.dumps(payload).encode() + b"\n" for payload in payloads))
            stdout, stderr = cli.communicate(timeout=5)
            assert [json.loads(line) for line in stdout.splitlines()] == payloads, (command, stdout)
            return request, cli.returncode, stderr
        finally:
            if cli.poll() is None:
                cli.kill()


def png(width, height):
    def chunk(tag, body):
        return (struct.pack(">I", len(body)) + tag + body +
                struct.pack(">I", zlib.crc32(tag + body)))

    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(b"".join(b"\0" + b"\xf0\0\0" * width
                                                 for _ in range(height)))) +
            chunk(b"IEND", b""))


def screenshot_exchange(binary, listener, env, success, runtime):
    output = Path(runtime, "window screenshot.png")
    image = png(3, 2)
    helper = Path(runtime, "grim")
    helper.write_text(
        f"#!{sys.executable}\nimport os, sys\n"
        "assert sys.argv[1:] == ['-s', '1', '-t', 'png', '-T', 'capture-target', '-']\n"
        "assert 'WAYLAND_SOCKET' not in os.environ\n"
        f"assert os.environ['WAYLAND_DISPLAY'] == {str(Path(runtime, 'right-display'))!r}\n"
        f"sys.stdout.buffer.write({image!r})\n"
    )
    helper.chmod(0o700)
    env = dict(env, PATH=runtime + os.pathsep + os.environ["PATH"], WAYLAND_SOCKET="999")
    result = {"window_id": 7, "frame_id": 31, "width": 3, "height": 2,
              "surface_x": -1, "surface_y": 0, "surface_width": 2, "surface_height": 1,
              "display": str(Path(runtime, "right-display")), "identifier": "capture-target"}
    args = [binary, "window", "screenshot", "7", "--output", str(output)]

    for stale in (False, True):
        prior = b"previous contents"
        output.write_bytes(prior)
        with subprocess.Popen(args, env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as cli:
            with listener.accept()[0] as peer, peer.makefile("rb") as requests:
                peer.settimeout(2)
                for request_id in (1, 2):
                    assert json.loads(requests.readline(65536)) == {
                        "v": 1, "id": request_id, "method": "query.window_capture",
                        "params": {"window_id": 7},
                    }
                    frame = dict(result, frame_id=32) if stale and request_id == 2 else result
                    peer.sendall(json.dumps(dict(success, id=request_id, result=frame)).encode() +
                                 b"\n")
            stdout, stderr = cli.communicate(timeout=5)
        if stale:
            assert cli.returncode != 0 and not stdout and b"geometry changed" in stderr, stderr
            assert output.read_bytes() == prior
        else:
            assert cli.returncode == 0 and not stderr, stderr
            expected = dict(result, output=str(output))
            del expected["display"], expected["identifier"]
            assert json.loads(stdout) == dict(success, result=expected)
            assert output.read_bytes() == image
        assert not list(Path(runtime).glob(".seaside-screenshot.*"))


def focused_connector(binary, listener, env, success):
    # An identity is free text from the monitor and may imitate the JSON around it.
    idle = {"connector": "eDP-1", "focused": False,
            "identity_selector": 'identity:","connector":"WRONG","focused":true'}
    active = {"connector": "HDMI-A-1", "focused": True, "identity_selector": None}
    for rows, expected in (([idle, active], b"HDMI-A-1\n"), ([active, idle], b"HDMI-A-1\n"),
                           ([idle], b""), ([], b"")):
        with subprocess.Popen([binary, "outputs", "--focused-connector"], env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as cli:
            with listener.accept()[0] as peer, peer.makefile("rb") as requests:
                peer.settimeout(2)
                assert json.loads(requests.readline(65536))["method"] == "query.outputs"
                peer.sendall(json.dumps(dict(success, result={"outputs": rows})).encode() + b"\n")
            stdout, stderr = cli.communicate(timeout=5)
        assert stdout == expected, (rows, stdout)
        if expected:
            assert cli.returncode == 0 and not stderr, stderr
        else:
            assert cli.returncode != 0 and b"No monitor is focused" in stderr, stderr


def main():
    binary = sys.argv[1]
    commands = [
        (["status"], "query.status", {}),
        (["version"], "query.version", {}),
        (["bindings"], "query.bindings", {}),
        (["outputs"], "query.outputs", {}),
        (["workspaces"], "query.workspaces", {}),
        (["windows"], "query.windows", {}),
        (["focus"], "query.focus", {}),
        (["focus", "left"], "action.focus", {"direction": "left"}),
        (["workspace", "3"], "action.workspace_select", {"workspace_id": 3}),
        (["launch", "--workspace", "2", "--", "foot", "--title", "Two words", ""],
         "action.launch_workspace", {"workspace_id": 2, "argv": ["foot", "--title", "Two words", ""]}),
        (["scratchpad", "toggle"], "action.scratchpad_toggle", {}),
        (["window", "toggle-tiling"], "action.window_toggle_tiling", {}),
        (["window", "toggle-pin"], "action.window_toggle_pin", {}),
        (["window", "toggle-always-on-top"], "action.window_toggle_always_on_top", {}),
        (["window", "toggle-always-on-top", "42"], "action.window_toggle_always_on_top",
         {"window_id": 42}),
        (["window", "focus", "42"], "action.window_focus", {"window_id": 42}),
        (["window", "toggle-maximize"], "action.window_toggle_maximize", {}),
        (["window", "toggle-fullscreen"], "action.window_toggle_fullscreen", {}),
        (["window", "close"], "action.window_close", {}),
        (["window", "move", "left"], "action.window_move", {"direction": "left"}),
        (["window", "swap", "left"], "action.window_swap", {"direction": "left"}),
        (["window", "resize", "right", "32"], "action.window_resize",
         {"direction": "right", "delta": 32}),
        (["window", "resize", "right"], "action.window_resize", {"direction": "right"}),
        (["window", "to-workspace", "3"], "action.window_to_workspace", {"workspace_id": 3}),
        (["window", "move-background", "42", "--workspace", "3"],
         "action.window_move_background", {"workspace_id": 3, "window_id": 42}),
        (["window", "to-scratchpad"], "action.window_to_scratchpad", {}),
        (["night-light", "status"], "query.night_light", {}),
        (["night-light", "on"], "action.night_light_set", {"enabled": True}),
        (["night-light", "off"], "action.night_light_set", {"enabled": False}),
        (["night-light", "toggle"], "action.settings_update",
         {"setting": "night_light.enabled", "value": "toggle"}),
        (["adaptive-sync", "status"], "query.adaptive_sync", {}),
        (["adaptive-sync", "off"], "action.settings_update",
         {"setting": "render.adaptive_sync", "value": "off"}),
        (["adaptive-sync", "fullscreen"], "action.settings_update",
         {"setting": "render.adaptive_sync", "value": "fullscreen"}),
        (["adaptive-sync", "always"], "action.settings_update",
         {"setting": "render.adaptive_sync", "value": "always"}),
        (["adaptive-sync", "toggle"], "action.settings_update",
         {"setting": "render.adaptive_sync", "value": "toggle"}),
        (["settings", "set", "render.adaptive_sync", "always"], "action.settings_update",
         {"setting": "render.adaptive_sync", "value": "always"}),
        (["tearing", "status"], "query.tearing", {}),
        (["tearing", "always"], "action.settings_update",
         {"setting": "render.tearing", "value": "always"}),
        (["tearing", "client"], "action.settings_update",
         {"setting": "render.tearing", "value": "client"}),
        (["tearing", "off"], "action.settings_update",
         {"setting": "render.tearing", "value": "off"}),
        (["tearing", "toggle"], "action.settings_update",
         {"setting": "render.tearing", "value": "toggle"}),
        (["settings"], "query.settings", {}),
        (["colors"], "query.colors", {}),
        (["settings", "set", "night_light.temperature_kelvin", "5100"], "action.settings_update",
         {"setting": "night_light.temperature_kelvin", "value": 5100}),
        (["settings", "set", "cursor.theme", "Adwaita"], "action.settings_update",
         {"setting": "cursor.theme", "value": "Adwaita"}),
        (["settings", "set", "cursor.size", "32"], "action.settings_update",
         {"setting": "cursor.size", "value": 32}),
        (["settings", "set", "cursor.size", "auto"], "action.settings_update",
         {"setting": "cursor.size", "value": "auto"}),
        (["settings", "set", "power.profile", "system"], "action.settings_update",
         {"setting": "power.profile", "value": None}),
        (["settings", "set", "window.allow_edge_drag", "true"], "action.settings_update",
         {"setting": "window.allow_edge_drag", "value": True}),
        (["settings", "set", "clipboard.history", "true"], "action.settings_update",
         {"setting": "clipboard.history", "value": True}),
        (["settings", "set", "window.float_fixed_size", "false"], "action.settings_update",
         {"setting": "window.float_fixed_size", "value": False}),
        (["settings", "set", "render.overlays_over_fullscreen", "true"], "action.settings_update",
         {"setting": "render.overlays_over_fullscreen", "value": True}),
        (["settings", "set", "idle.display_off_after_minutes", "15"], "action.settings_update",
         {"setting": "idle.display_off_after_minutes", "value": 15}),
        (["keybind", "set", "Super+N", "night_light toggle"], "action.settings_update",
         {"setting": "keybinds", "chord": "Super+N", "value": "night_light toggle"}),
        (["keybind", "unset", "Super+N"], "action.settings_update",
         {"setting": "keybinds", "chord": "Super+N", "value": None}),
        (["keybind", "reset"], "action.settings_update",
         {"setting": "keybinds", "value": None}),
        (["debug", "render"], "query.diagnostics", {}),
        (["trace", "start"], "trace.start", {}),
        (["trace", "stop"], "trace.stop", {}),
        (["trace", "export"], "trace.export", {}),
        (["exit"], "action.exit", {}),
    ]
    with tempfile.TemporaryDirectory(prefix="ipc-") as runtime:
        directory = Path(runtime, "seaside")
        directory.mkdir(mode=0o700)
        path = str(directory / "wayland-cli.sock")
        env = dict(os.environ, SEASIDE_SOCKET=path, XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY="unused")
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            listener.bind(path)
            listener.listen()
            listener.settimeout(5)
            success = {"v": 1, "id": 1, "seq": 4, "ok": True, "result": {}}
            for args, method, params in commands:
                request, status, stderr = exchange(binary, listener, env, args, success)
                assert request == {"v": 1, "id": 1, "method": method, "params": params}, request
                assert status == 0 and not stderr, (args, status, stderr)

            screenshot_exchange(binary, listener, env, success, runtime)
            focused_connector(binary, listener, env, success)

            del env["SEASIDE_SOCKET"]
            env["WAYLAND_DISPLAY"] = "wayland-cli"
            failure = {"v": 1, "id": 1, "seq": 4, "ok": False,
                       "error": {"code": "no_target", "message": "No focused window"}}
            request, status, stderr = exchange(binary, listener, env, ["window", "close"], failure)
            assert request["method"] == "action.window_close"
            assert status != 0 and b"no_target" in stderr, (status, stderr)

            env["WAYLAND_DISPLAY"] = runtime + "/wayland-cli"
            ack = dict(success, result={"subscribed": True})
            event = {"v": 1, "event": "window.destroyed", "seq": 5, "data": {"window_id": 3}}
            for args, params in ((["events"], {}),
                                 (["events", "window.destroyed", "window.focused"],
                                  {"events": ["window.destroyed", "window.focused"]})):
                request, status, stderr = exchange(binary, listener, env, args, ack, event)
                assert request["method"] == "events.subscribe" and request["params"] == params
                assert status != 0 and b"closed the connection" in stderr, (status, stderr)

        invalid = subprocess.run([binary, "workspace", "0"], env=env, capture_output=True, timeout=5)
        assert invalid.returncode != 0 and not invalid.stdout and b"workspace_id" in invalid.stderr
        invalid = subprocess.run([binary, "events", "window.mapped", "window.closed"], env=env,
                                 capture_output=True, timeout=5)
        assert invalid.returncode != 0 and not invalid.stdout, invalid
        assert b'Unknown event "window.closed"' in invalid.stderr, invalid
        assert b"window.destroyed" in invalid.stderr, invalid
        missing = subprocess.run([binary, "status"], env=env, capture_output=True, timeout=5)
        assert missing.returncode != 0 and not missing.stdout and missing.stderr


if __name__ == "__main__":
    main()
