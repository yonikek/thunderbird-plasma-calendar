#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Checks the names that the parts of this project use to talk to each other.

The QML page, the C++ model behind it, the Plasma provider, the native host and
the extension are built and tested separately. They share names that no
compiler checks: model roles, QML members, configuration keys, D-Bus signals,
the native host's name and the extension's identifier, and error codes. A
rename that misses one side breaks the feature without breaking any other test.

It also checks test hygiene: the host and the provider announce changes on the
D-Bus session bus, so a test that starts either without isolating the bus would
send signals to the user's real session (and could receive theirs).

Usage: contract.py /path/to/source-root
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

failures: list[str] = []


def check(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def read(root: Path, relative: str) -> str:
    return (root / relative).read_text(encoding="utf-8")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/source-root", file=sys.stderr)
        return 2
    root = Path(sys.argv[1])

    qml = read(root, "src/ThunderbirdCalendarConfig.qml")
    model_h = read(root, "src/calendarconfigmodel.h")
    model_cpp = read(root, "src/calendarconfigmodel.cpp")
    plugin_cpp = read(root, "src/calendareventplugin.cpp")
    plugin_h = read(root, "src/calendareventplugin.h")
    host_cpp = read(root, "src/nativehost.cpp")
    common_h = read(root, "src/cachecommon.h")
    cmake = read(root, "CMakeLists.txt")
    background = read(root, "extension/background.js")
    host_manifest = read(root, "native-messaging-host.json.in")
    ext_manifest = read(root, "extension/manifest.json")
    installer = read(root, "installer/install.sh")
    readme = read(root, "README.md")

    # --- release installer <-> the components it installs -------------------
    def setting(name: str) -> str:
        found = re.search(rf"^{name}=(\S+)$", installer, re.MULTILINE)
        check(found is not None, f"installer/install.sh does not set {name}")
        return found.group(1) if found else ""

    gecko_id = json.loads(ext_manifest)["browser_specific_settings"]["gecko"]["id"]
    check(setting("EXTENSION_ID") == gecko_id, "the installer and the extension manifest disagree on the ID")
    check(f'"{setting("HOST_NAME")}"' in host_manifest, "the installer writes a manifest for another host name")
    check(f"OUTPUT_NAME {setting('HOST_BINARY')}" in cmake or f"add_executable({setting('HOST_BINARY')}" in cmake,
          "the installer copies a host binary that is not built")
    check(setting("XPI") in cmake, "the installer copies an XPI that is not built")
    for name in ("PROXY_NAME", "PROXY_PREF"):
        check(setting(name) in readme, f"the installer's {name} is not the one the README documents")

    # --- QML page <-> model --------------------------------------------------
    roles = set(re.findall(r'\{\s*\w+Role\s*,\s*"(\w+)"\s*\}', model_cpp))
    check(roles, "no model roles found in calendarconfigmodel.cpp")

    delegate = re.findall(r"required property (\w+) (\w+)", qml)
    check(delegate, "the QML delegate declares no required properties")
    expected_types = {"calendarId": "string", "calendarName": "string", "calendarEnabled": "bool"}
    for qml_type, name in delegate:
        check(name in roles, f"the QML delegate requires '{name}', which is not a model role {sorted(roles)}")
        check(expected_types.get(name) == qml_type,
              f"the QML delegate declares '{name}' as {qml_type}, expected {expected_types.get(name)}")
    for name in roles:
        check(any(n == name for _, n in delegate), f"the model role '{name}' is not used by the QML delegate")

    properties = set(re.findall(r"Q_PROPERTY\(\w+\s+(\w+)\s", model_h))
    invokables = {name: len([a for a in args.split(",") if a.strip()])
                  for name, args in re.findall(r"Q_INVOKABLE\s+\w+\s+(\w+)\(([^)]*)\)", model_h)}
    members = set(re.findall(r"\bcalendarModel\.(\w+)", qml))
    check(members, "the QML page does not use its model")
    for member in members:
        check(member in properties or member in invokables,
              f"the QML page uses calendarModel.{member}, which the model does not provide")
    for name, args in re.findall(r"\bcalendarModel\.(\w+)\(([^)]*)\)", qml):
        if name in invokables:
            count = len([a for a in args.split(",") if a.strip()])
            check(count == invokables[name], f"calendarModel.{name} takes {invokables[name]} argument(s), the QML passes {count}")

    # --- The page's contract with Plasma ------------------------------------------
    check(re.search(r"\bsignal\s+configurationChanged\(\)", qml), "the QML page must declare signal configurationChanged()")
    check(re.search(r"\bfunction\s+saveConfig\(\)", qml), "the QML page must declare function saveConfig()")
    check("calendarModel.saveConfig()" in qml, "saveConfig() of the page must save the model")

    # --- QML module name and element ------------------------------------------------
    uri = re.search(r"URI\s+([\w.]+)", cmake)
    check(uri is not None and f"import {uri.group(1)}" in qml,
          "the QML page must import the module URI declared in CMakeLists.txt")
    model_class = re.search(r"class\s+(\w+)\s*:\s*public\s+QAbstractListModel", model_h)
    check(model_class and "QML_ELEMENT" in model_h, "the model must be a QML_ELEMENT")
    check(model_class and re.search(rf"\b{model_class.group(1)}\s*\{{", qml), "the QML page must instantiate the model class")

    # --- Settings shared by the settings page and the provider ----------------------
    model_groups = set(re.findall(r'group\(QStringLiteral\("([^"]+)"\)\)', model_cpp))
    plugin_group = re.search(r'ConfigGroupName\s*=\s*"([^"]+)"', plugin_cpp)
    check(plugin_group is not None and model_groups == {plugin_group.group(1)},
          f"the settings page writes group {sorted(model_groups)}, the provider reads {plugin_group and plugin_group.group(1)}")
    for key in ("calendars", "showStaleEvents", "showMultiDayEventsOnEveryDay"):
        check(f'QStringLiteral("{key}")' in model_cpp and f'QStringLiteral("{key}")' in plugin_cpp,
              f"the configuration key '{key}' must be used by both the settings page and the provider")

    # --- D-Bus signals ----------------------------------------------------------------
    emitted = set(re.findall(r'createSignal\([^;]*?QStringLiteral\("(\w+)"\)', host_cpp, re.S)) | \
              set(re.findall(r'createSignal\([^;]*?QStringLiteral\("(\w+)"\)', model_cpp, re.S))
    connected = dict(re.findall(r'QStringLiteral\("(\w+)"\),\s*this,\s*SLOT\((\w+)\(', plugin_cpp))
    check(emitted, "no D-Bus signals found in the host and the model")
    check(set(connected) == emitted,
          f"the provider listens for {sorted(connected)}, the host and the settings page emit {sorted(emitted)}")
    for slot in connected.values():
        check(re.search(rf"\bvoid\s+{slot}\(", plugin_h), f"the provider connects to a slot {slot}() that its header does not declare")
    for source, text in (("the host", host_cpp), ("the settings page", model_cpp), ("the provider", plugin_cpp)):
        check("BusPath" in text and "BusInterface" in text, f"{source} must use the shared BusPath and BusInterface")
    check('BusPath = "/org/kde/ThunderbirdCalendar"' in common_h and 'BusInterface = "org.kde.ThunderbirdCalendar"' in common_h,
          "the D-Bus path and interface in cachecommon.h changed; update every user and this test deliberately")

    # --- Native messaging: host name and extension identifier ----------------------------
    host_name = re.search(r'"name":\s*"([^"]+)"', host_manifest)
    extension_host = re.search(r'NATIVE_HOST\s*=\s*"([^"]+)"', background)
    check(host_name and extension_host and host_name.group(1) == extension_host.group(1),
          "the extension connects to a different native host name than the host manifest declares")
    extension_id = re.search(r'"id":\s*"([^"]+)"', ext_manifest)
    allowed = re.findall(r'"([^"]+@[^"]+)"', host_manifest)
    check(extension_id and allowed == [extension_id.group(1)],
          f"the host manifest allows {allowed}, the extension is {extension_id and extension_id.group(1)}")

    # --- Error codes the extension acts on must exist --------------------------------------
    sets = re.findall(r"new Set\(\[(.*?)\]\)", background, re.S)
    codes = {code for body in sets for code in re.findall(r'"([A-Z_]+)"', body)}
    check(codes, "no error code sets found in background.js")
    created_by_extension = set(re.findall(r'error\.code\s*=\s*"([A-Z_]+)"', background))
    for code in sorted(codes):
        check(f'"{code}"' in host_cpp or code in created_by_extension,
              f"the extension handles the error code {code}, which neither the host nor the extension produces")

    # --- Tests must not reach the user's real D-Bus session ------------------------------
    for script in sorted((root / "tests").glob("native-host-*.py")):
        text = script.read_text(encoding="utf-8")
        if script.name == "native-host-event-deltas.py":
            check("dbus-run-session" in text, f"{script.name} must run inside its own D-Bus session")
        else:
            check("DBUS_SESSION_BUS_ADDRESS" in text,
                  f"{script.name} starts the native host without isolating the D-Bus session bus")
    for source in sorted((root / "tests").glob("*.cpp")):
        text = source.read_text(encoding="utf-8")
        if "ThunderbirdCalendarEventsPlugin" in text or "CalendarConfigModel" in text:
            check('qputenv("DBUS_SESSION_BUS_ADDRESS"' in text,
                  f"{source.name} uses D-Bus code without isolating the session bus")

    if failures:
        print("Contract test failed:", file=sys.stderr)
        for failure in failures:
            print(f"  - {failure}", file=sys.stderr)
        return 1
    print(f"Contract test passed: {len(roles)} model roles, {len(members)} QML members, the configuration, "
          f"D-Bus signals {sorted(emitted)}, native messaging names and {len(codes)} error codes agree, and no test reaches the real session bus.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
