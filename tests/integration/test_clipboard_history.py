#!/usr/bin/env python3
"""Check the clipboard history script against stand-ins for Wofi and wl-clipboard."""

import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

script = Path(sys.argv[1]).resolve()

STUBS = {
    # Shows its input to the test and answers with the line the test asks for.
    "wofi": 'printf "%s\\n" "$@" > "$T/wofi-args"; cat > "$T/menu"\n'
            '[ -s "$T/answer" ] || exit 1; grep -m1 -- "$(cat "$T/answer")" "$T/menu"\n',
    "wl-copy": 'if [ "$1" = --clear ]; then : > "$T/cleared"; else cat > "$T/copied"; fi\n',
    "wl-paste": 'case "$1" in --list-types) cat "$T/types" 2>/dev/null ;;\n'
                '*) printf "%s\\n" "$@" > "$T/watch-args"; exec sleep 60 ;; esac\n',
    # Finds an open list only when the test says so.
    "pkill": '[ -e "$T/open" ]\n',
    "seasidectl": 'printf "%s " "$@" > "$T/ctl"\n',
}


def wait_for(condition, what):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        if condition():
            return
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {what}")


with tempfile.TemporaryDirectory(prefix="clipboard-") as directory:
    root = Path(directory)
    (root / "bin").mkdir()
    for name, body in STUBS.items():
        stub = root / "bin" / name
        stub.write_text("#!/bin/sh\n" + body)
        stub.chmod(0o755)
    (root / "seaside").mkdir(mode=0o700)
    history = root / "seaside/wayland-7.clipboard"
    env = {**os.environ, "PATH": f"{root / 'bin'}:{os.environ['PATH']}", "T": str(root),
           "XDG_RUNTIME_DIR": str(root), "WAYLAND_DISPLAY": "wayland-7"}
    env.pop("CLIPBOARD_STATE", None)

    def run(command, data=b"", status=0, **extra):
        result = subprocess.run([script, command], input=data, env={**env, **extra},
                                capture_output=True, timeout=20)
        assert result.returncode == status, (command, result)
        assert status or not result.stderr, (command, result.stderr)

    def pick(answer):
        (root / "answer").write_text(answer)
        (root / "copied").unlink(missing_ok=True)
        run("pick")
        copied = root / "copied"
        return (root / "menu").read_text().splitlines(), copied.read_bytes() if copied.exists() else None

    run("nonsense", status=2)

    # While it is off, nothing is stored and the shortcut offers to turn it on.
    run("store", b"ignored")
    assert not history.exists()
    menu, _ = pick("Cancel")
    assert menu == ["Turn on clipboard history", "Cancel"], menu
    assert not (root / "ctl").exists()
    pick("Turn on")
    assert (root / "ctl").read_text().split() == ["settings", "set", "clipboard.history", "true"]

    history.mkdir()
    (history / "0000000009-stale").write_text("from a session that was killed")
    watch = subprocess.Popen([script, "watch"], env=env, start_new_session=True)
    try:
        wait_for((root / "watch-args").exists, "the watcher")
        assert (root / "watch-args").read_text().splitlines()[:3] == ["--type", "text", "--watch"]
        assert history.stat().st_mode & 0o777 == 0o700
        menu, _ = pick("Nothing")
        assert menu == ["Nothing copied yet"], menu

        # Newest first, one line each, and the exact text comes back.
        texts = [b"first", "zwei \u00e4\u00f6\n\tlines\n".encode(), b"  <b>50%</b> & 'more'  ", b"x" * 5000]
        for text in texts:
            run("store", text)
        menu, copied = pick("^2 ")
        assert menu[0] == "1  " + "x" * 200, menu
        assert menu[1].rstrip() == "2  <b>50%</b> & 'more'", menu
        assert menu[2].rstrip() == "3  zwei \u00e4\u00f6  lines", menu
        assert menu[3] == "4  first", menu
        assert copied == texts[2], copied
        assert pick("^3 ")[1] == texts[1]
        args = (root / "wofi-args").read_text().splitlines()
        assert "--cache-file=/dev/null" in args and "allow_markup=false" in args, args

        # Pressing the shortcut while the list is open closes it.
        (root / "open").touch()
        (root / "menu").write_text("untouched")
        assert pick("^1 ") == (["untouched"], None)
        (root / "open").unlink()

        # Escape copies nothing. Copying a text again moves it to the top.
        assert pick("")[1] is None
        run("store", b"first")
        menu, _ = pick("")
        assert len(menu) == 4 and menu[0] == "1  first", menu

        # Blank, private, oversized and cleared copies are left out.
        run("store", b" \n\t ")
        run("store", b"hunter2", CLIPBOARD_STATE="sensitive")
        run("store", b"", CLIPBOARD_STATE="clear")
        (root / "types").write_text("text/plain\nx-kde-passwordManagerHint\n")
        run("store", b"hunter2")
        (root / "types").unlink()
        run("store", b"y" * (1024 * 1024 + 1))
        assert len(pick("")[0]) == 4
        run("store", b"z" * (1024 * 1024))
        assert len(pick("")[0]) == 5
        for entry in history.iterdir():
            assert entry.stat().st_mode & 0o777 == 0o600 and b"hunter2" not in entry.read_bytes()

        # Only the newest 50 stay.
        for number in range(55):
            run("store", f"entry {number}".encode())
        menu, copied = pick("^50 ")
        assert len(menu) == 50 and menu[0] == "1  entry 54" and copied == b"entry 5", (menu, copied)

        run("clear")
        assert (root / "cleared").exists() and not list(history.iterdir())
        run("store", b"after")
        assert pick("")[0] == ["1  after"]
    finally:
        os.killpg(watch.pid, signal.SIGTERM)
        watch.wait(10)
    # The history goes away with the watcher.
    assert not history.exists()
    assert list((root / "seaside").iterdir()) == []

print("clipboard history: ok")
