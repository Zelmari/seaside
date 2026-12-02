"""Collect notices from the cursor sources and protocols compiled into wlroots."""

from pathlib import Path
import sys
from textwrap import dedent
from xml.etree import ElementTree

for path in map(Path, sys.argv[1:]):
    if path.suffix == ".xml":
        notice = dedent(ElementTree.parse(path).findtext("copyright", "")).strip()
    else:
        header, end, _ = path.read_text().partition("*/")
        if not end or not header.startswith("/*"):
            raise ValueError(f"Missing license header in {path}")
        notice = header + end
    if "copyright" not in notice.lower():
        raise ValueError(f"Missing copyright in {path}")
    print(f"{path.name}\n\n{notice}\n")
