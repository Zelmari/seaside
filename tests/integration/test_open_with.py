#!/usr/bin/env python3
"""Check which application opens each file type, inside isolated XDG directories."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

HTTP = "x-scheme-handler/http"
HTTPS = "x-scheme-handler/https"
HTML = "text/html"
XHTML = "application/xhtml+xml"
PDF = "application/pdf"
JSON = "application/json"
XML = "application/xml"
XML_ALIAS = "text/xml"
SVG = "image/svg+xml"
DOCUMENTS = (JSON, PDF, XML, SVG, XML_ALIAS)
FIREFOX = "firefox.desktop"
READER = "org.example.Reader.desktop"
EDITOR = "editor.desktop"
FEDORA_FIREFOX = "org.mozilla.firefox.desktop"
# The MimeType line of Fedora 45's Firefox package.
FEDORA_TYPES = ("text/html;text/xml;application/xhtml+xml;application/vnd.mozilla.xul+xml;text/mml;"
                "x-scheme-handler/http;x-scheme-handler/https;")
APPS = {
    FIREFOX: (HTTP, HTTPS, HTML, XHTML, *DOCUMENTS, "image/png"),
    READER: (PDF,),
    EDITOR: (HTML, JSON, XML, "text/plain"),
}
INITIAL = f"[Default Applications]\ntext/plain={EDITOR};\n{JSON}={EDITOR};\n"


class Desktop:
    def __init__(self, executable, root):
        self.root = root
        self.config = root / "config/seaside/config.toml"
        self.mime = root / "config/seaside-mimeapps.list"
        self.config.parent.mkdir(parents=True)
        self.entries = root / "data/applications"
        self.entries.mkdir(parents=True)
        (root / "runtime").mkdir(mode=0o700)
        (root / "share").mkdir()
        (root / "share/mime").symlink_to("/usr/share/mime", target_is_directory=True)
        stub = root / "stub"
        stub.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "${0%/*}/launches"\n')
        stub.chmod(0o700)
        for name, types in APPS.items():
            (self.entries / name).write_text(
                f"[Desktop Entry]\nType=Application\nName={name}\nExec={stub} {name} %U\n"
                f"MimeType={';'.join(types)};\n")
        self.index()
        self.mime.write_text(INITIAL)
        self.env = {**os.environ, "HOME": str(root), "XDG_CONFIG_HOME": str(root / "config"),
                    "XDG_DATA_HOME": str(root / "data"), "XDG_CONFIG_DIRS": str(root / "etc"),
                    "XDG_DATA_DIRS": str(root / "share"), "XDG_RUNTIME_DIR": str(root / "runtime"),
                    "XDG_CURRENT_DESKTOP": "Seaside", "GIO_USE_VFS": "local"}
        for key in ("DBUS_SESSION_BUS_ADDRESS", "GIO_USE_PORTALS"):
            self.env.pop(key, None)
        self.session = subprocess.Popen([executable, self.config, self.mime], env=self.env,
                                        text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def index(self):
        subprocess.run(["update-desktop-database", str(self.entries)], check=True, timeout=5)

    def apply(self, open_with=None, browser="firefox"):
        text = f"[applications]\ndefault_browser = {json.dumps(browser)}\n"
        if open_with is not None:
            text += "[applications.open_with]\n"
            text += "".join(f"{json.dumps(k)} = {json.dumps(v)}\n" for k, v in open_with.items())
        self.config.write_text(text)
        self.session.stdin.write("apply\n")
        self.session.stdin.flush()
        status = json.loads(self.session.stdout.readline())
        assert "error" not in status, status
        return status

    def defaults(self):
        """The managed associations, without the ownership data."""
        section, found = None, {}
        for line in self.mime.read_text().splitlines():
            if line.startswith("["):
                section = line
            elif section == "[Default Applications]" and "=" in line:
                key, _, value = line.partition("=")
                found[key] = value
        return found

    def opens(self, name, content, app):
        file = self.root / name
        file.write_text(content)
        log = self.root / "launches"
        log.unlink(missing_ok=True)
        subprocess.run(["gio", "open", str(file)], env=self.env, check=True, timeout=5)
        deadline = time.monotonic() + 5
        while not (log.exists() and log.read_text().endswith("\n")):
            assert time.monotonic() < deadline, f"{name} did not open"
            time.sleep(0.02)
        assert log.read_text() == f"{app} {file}\n", log.read_text()


def expect(status, mime, state, effective):
    entry = status["open_with"][mime]
    assert (entry["state"], entry["effective"]) == (state, effective), (mime, entry)
    assert bool(entry["message"]) == (state in ("unavailable", "not-effective")), entry
    return entry


def check_file_types(desktop):
    initial = desktop.defaults()

    # Without a table, Firefox opens the documents it displays and nothing else.
    status = desktop.apply()
    assert set(status["open_with"]) == set(DOCUMENTS), status
    for mime in DOCUMENTS:
        assert expect(status, mime, "applied", FIREFOX)["requested"] == "firefox"
    assert set(desktop.defaults()) == {*initial, HTTP, HTTPS, HTML, XHTML, *DOCUMENTS}
    assert desktop.defaults()[JSON] == f"{FIREFOX};{EDITOR};"
    desktop.opens("a file.pdf", "%PDF-1.4\n", FIREFOX)
    desktop.opens("data.json", "{}\n", FIREFOX)
    desktop.opens("image.svg", '<svg xmlns="http://www.w3.org/2000/svg"/>\n', FIREFOX)
    desktop.opens("notes.txt", "text\n", EDITOR)
    before = desktop.mime.read_bytes()
    desktop.apply()
    assert desktop.mime.read_bytes() == before

    # A table is the complete list, so the other types return to what they were.
    status = desktop.apply({PDF: READER})
    assert set(status["open_with"]) == {PDF}, status
    expect(status, PDF, "applied", READER)
    assert desktop.defaults()[PDF] == f"{READER};"
    assert desktop.defaults()[JSON] == initial[JSON]
    assert not {XML, XML_ALIAS, SVG} & set(desktop.defaults())
    desktop.opens("a file.pdf", "%PDF-1.4\n", READER)

    # An explicit HTML entry wins over the browser, which keeps web links.
    status = desktop.apply({HTML: EDITOR})
    expect(status, HTML, "applied", EDITOR)
    assert status["state"] == "applied", status
    assert status["effective"] == {HTTP: FIREFOX, HTTPS: FIREFOX, HTML: EDITOR, XHTML: FIREFOX}
    assert desktop.defaults()[HTML] == f"{EDITOR};"
    desktop.opens("page.html", "<!doctype html>\n", EDITOR)
    status = desktop.apply({})
    assert status["open_with"] == {} and status["effective"][HTML] == FIREFOX, status

    # Unusable applications leave the previous default alone and say why.
    desktop.apply({JSON: "firefox"})
    entry = expect(desktop.apply({JSON: "missing.desktop"}), JSON, "unavailable", EDITOR)
    assert entry["message"] == "The desktop entry is unavailable", entry
    assert desktop.defaults()[JSON] == initial[JSON]
    entry = expect(desktop.apply({JSON: READER}), JSON, "unavailable", EDITOR)
    assert entry["message"] == "The desktop entry does not list this file type", entry
    assert desktop.defaults()[JSON] == initial[JSON]

    # File types do not depend on a usable browser, and an empty table with no
    # browser leaves the file as it was.
    status = desktop.apply({PDF: READER}, browser="missing.desktop")
    assert status["state"] == "unavailable", status
    expect(status, PDF, "applied", READER)
    desktop.apply({}, browser="missing.desktop")
    assert desktop.mime.read_text().strip() == INITIAL.strip(), desktop.mime.read_text()

    # GIO treats both XML names as one type, so two applications cannot both apply.
    status = desktop.apply({XML: EDITOR, XML_ALIAS: "firefox"})
    states = {status["open_with"][mime]["state"] for mime in (XML, XML_ALIAS)}
    assert states == {"applied", "not-effective"}, status
    desktop.apply({}, browser="missing.desktop")


def check_external_changes(desktop):
    desktop.apply({PDF: "firefox", JSON: "firefox"})
    desktop.mime.write_text(desktop.mime.read_text().replace(
        f"{PDF}={FIREFOX};\n", f"{PDF}={READER};\n", 1))
    status = desktop.apply({PDF: "firefox", JSON: "firefox"})
    expect(status, PDF, "external-override", READER)
    expect(status, JSON, "applied", FIREFOX)
    assert status["state"] == "applied", status
    # Choosing another application takes over again and falls back to the new value.
    (desktop.entries / "vendor.desktop").write_bytes((desktop.entries / READER).read_bytes())
    desktop.index()
    expect(desktop.apply({PDF: "vendor.desktop"}), PDF, "applied", "vendor.desktop")
    assert desktop.defaults()[PDF] == f"vendor.desktop;{READER};"
    desktop.apply({}, browser="missing.desktop")
    assert desktop.defaults()[PDF] == f"{READER};"

    # Releasing a type keeps a newer external choice, not the value from before.
    desktop.mime.write_text(f"{INITIAL}{PDF}={READER};\n")
    expect(desktop.apply({PDF: "firefox"}), PDF, "applied", FIREFOX)
    desktop.mime.write_text(desktop.mime.read_text().replace(
        f"{PDF}={FIREFOX};{READER};\n", f"{PDF}={EDITOR};\n", 1))
    desktop.apply({}, browser="missing.desktop")
    assert desktop.defaults()[PDF] == f"{EDITOR};", desktop.defaults()
    desktop.mime.write_text(INITIAL)


def check_partial_firefox_entry(desktop):
    """Some packages list only part of what Firefox displays."""
    original = desktop.entries / FIREFOX
    packaged = desktop.entries / FEDORA_FIREFOX
    text = original.read_text()
    original.unlink()
    packaged.write_text("".join(f"MimeType={FEDORA_TYPES}\n" if line.startswith("MimeType=") else line
                                for line in text.splitlines(keepends=True)))
    desktop.index()
    status = desktop.apply()
    assert status["state"] == "applied", status
    for mime in DOCUMENTS:
        expect(status, mime, "applied", FEDORA_FIREFOX)
    # Another installed application lists PDF, but the configured application still wins.
    desktop.opens("a file.pdf", "%PDF-1.4\n", FIREFOX)
    desktop.opens("data.json", "{}\n", FIREFOX)
    images = {mime: "firefox" for mime in ("image/png", "image/jpeg", "video/webm")}
    status = desktop.apply(images)
    for mime in images:
        expect(status, mime, "applied", FEDORA_FIREFOX)
    # Other types and explicit desktop entry IDs still depend on the entry.
    expect(desktop.apply({"audio/flac": "firefox"}), "audio/flac", "unavailable", None)
    expect(desktop.apply({PDF: FEDORA_FIREFOX}), PDF, "unavailable", READER)
    expect(desktop.apply({XML_ALIAS: FEDORA_FIREFOX}), XML_ALIAS, "applied", FEDORA_FIREFOX)
    desktop.apply({}, browser="missing.desktop")
    packaged.unlink()
    original.write_text(text)
    desktop.index()


def check_upgrade(desktop):
    """Ownership data from versions that only managed the browser."""
    old = (f"[Default Applications]\ntext/plain={EDITOR};\n{HTTP}={FIREFOX};\n"
           f"{HTTPS}={FIREFOX};other.desktop;\n{HTML}={EDITOR};\n{XHTML}={FIREFOX};\n\n"
           f"[X-Seaside Browser]\n{HTTP}={FIREFOX};\n{HTTPS}={FIREFOX};other.desktop;\n"
           f"{HTTPS}-previous=other.desktop;\n{HTML}={FIREFOX};{EDITOR};\n"
           f"{HTML}-previous={EDITOR};\n{XHTML}={FIREFOX};\nselection={FIREFOX}\n")
    desktop.mime.write_text(old)
    status = desktop.apply()
    # HTML was changed outside Seaside before the upgrade.
    assert status["state"] == "external-override", status
    assert status["effective"][HTML] == EDITOR, status
    expect(status, PDF, "applied", FIREFOX)
    assert desktop.defaults()[HTTPS] == f"{FIREFOX};other.desktop;"
    desktop.apply({}, browser="missing.desktop")
    assert desktop.defaults() == {"text/plain": f"{EDITOR};", HTTPS: "other.desktop;",
                                  HTML: f"{EDITOR};"}, desktop.defaults()
    assert "X-Seaside" not in desktop.mime.read_text()


if __name__ == "__main__":
    if any(shutil.which(command) is None for command in ("gio", "update-desktop-database")):
        sys.exit(77)
    with tempfile.TemporaryDirectory() as directory:
        desktop = Desktop(sys.argv[1], Path(directory) / "open-with")
        with desktop.session:
            check_file_types(desktop)
            check_external_changes(desktop)
            check_partial_firefox_entry(desktop)
            check_upgrade(desktop)
            desktop.session.stdin.close()
            assert desktop.session.wait(timeout=5) == 0
