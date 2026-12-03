"""Collect notices from the cursor sources and protocols compiled into wlroots."""

import argparse
from pathlib import Path
from textwrap import dedent
from xml.etree import ElementTree

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--protocol-dir', type=Path, required=True)
parser.add_argument('inputs', nargs='+', type=Path)
args = parser.parse_args()
protocol_dir = args.protocol_dir.resolve()
package_copyright = protocol_dir.parent / 'doc/wayland-protocols/copyright'
package_notice = ''
if any(path.resolve() == package_copyright for path in args.inputs):
    package_notice = package_copyright.read_text().strip()

packaged_protocols = []
for path in args.inputs:
    if path.resolve() == package_copyright:
        continue
    if path.suffix == ".xml":
        notice = dedent(ElementTree.parse(path).findtext("copyright", "")).strip()
        if not notice and package_notice and path.resolve().is_relative_to(protocol_dir):
            packaged_protocols.append(path.name)
            continue
    else:
        header, end, _ = path.read_text().partition("*/")
        if not end or not header.startswith("/*"):
            raise ValueError(f"Missing license header in {path}")
        notice = header + end
    if "copyright" not in notice.lower():
        raise ValueError(f"Missing copyright in {path}")
    print(f"{path.name}\n\n{notice}\n")

if packaged_protocols:
    if 'copyright' not in package_notice.lower():
        raise ValueError(f'Missing copyright in {package_copyright}')
    print(f"{', '.join(packaged_protocols)}\n\n{package_notice}\n")
