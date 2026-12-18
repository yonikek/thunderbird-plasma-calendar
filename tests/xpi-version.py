#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that a built XPI matches the VERSION file and the extension sources.

Usage: xpi-version.py /path/to/thunderbird-plasma-calendar.xpi /path/to/source-root
"""

import json
import sys
import zipfile
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} /path/to/file.xpi /path/to/source-root", file=sys.stderr)
        return 2
    xpi = Path(sys.argv[1])
    source_root = Path(sys.argv[2])
    extension = source_root / "extension"
    expected_version = (source_root / "VERSION").read_text(encoding="utf-8").strip()

    with zipfile.ZipFile(xpi) as archive:
        names = sorted(archive.namelist())
        expected_names = sorted(
            path.relative_to(extension).as_posix()
            for path in extension.rglob("*")
            if path.is_file() and not path.name.endswith(("~", ".swp"))
        )
        if names != expected_names:
            print(f"XPI file list differs from extension/: {names} != {expected_names}", file=sys.stderr)
            return 1

        manifest = json.loads(archive.read("manifest.json"))
        if manifest.get("version") != expected_version:
            print(f"XPI manifest version {manifest.get('version')!r} != VERSION {expected_version!r}",
                  file=sys.stderr)
            return 1

        source_manifest = json.loads((extension / "manifest.json").read_text(encoding="utf-8"))
        source_manifest["version"] = expected_version
        if manifest != source_manifest:
            print("XPI manifest differs from extension/manifest.json beyond the version", file=sys.stderr)
            return 1

        for name in names:
            if name != "manifest.json" and archive.read(name) != (extension / name).read_bytes():
                print(f"XPI member {name} differs from the source file", file=sys.stderr)
                return 1

    print(f"XPI test passed: version {expected_version}, {len(names)} files match the sources.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
