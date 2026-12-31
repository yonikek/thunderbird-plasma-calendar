#!/usr/bin/env python3
"""The release installer, run against a fake home directory and system tree.

kdialog, pkexec, flatpak and the other system tools are stand-ins. Each test
lists the dialogs it expects with their answers, so a dialog that appears, or
is missing, fails the test.

Usage: python3 tests/installer.py [--package RELEASE.tar.gz]

With --package, the archive's own contents and installer are tested instead of
a stand-in package.
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HOST = "org.kde.plasma.thunderbird_calendar"
EXTENSION = "thunderbird-calendar-bridge@kde.org"
PROXY = "org.freedesktop.NativeMessagingProxy"
PREF = "widget.use-xdg-desktop-portal.native-messaging-proxy"
FLATPAK = "org.mozilla.thunderbird"

# One program stands in for every tool; it looks at the name it was run as.
STAND_IN = f"""#!{sys.executable}
import json, os, subprocess, sys
name, args = os.path.basename(sys.argv[0]), sys.argv[1:]
world = os.environ["FAKE_WORLD"]
state = json.load(open(world))

def save():
    json.dump(state, open(world, "w"))

state["calls"].append([name] + args)
save()
if name == "kdialog":
    kind = next(a for a in args[2:] if a.startswith("--"))[2:]
    if kind in ("msgbox", "error"):
        state["shown"].append([kind, args[-1]])
        save()
        sys.exit(0)
    if not state["answers"]:
        print("unexpected dialog: " + kind + " " + " ".join(args[3:]), file=open(world + ".problem", "a"))
        sys.exit(1)
    expected, text, answer = state["answers"].pop(0)
    state["shown"].append([kind] + args[3:])
    save()
    if expected != kind or text not in " ".join(args[3:]):
        print(f"expected {{expected}} containing {{text!r}}, got {{kind}}: {{args[3:]}}", file=open(world + ".problem", "a"))
        sys.exit(1)
    if answer is None:  # Cancel or No
        sys.exit(1)
    if answer is not True:
        print(answer)
elif name == "ldd":
    print("\\tlibQt6Core.so.6 => " + state["qt"] + " (0x0000)")
    if state["missing"]:
        print("\\t" + state["missing"])
elif name == "pkexec":
    if state["refuse_root"]:
        sys.exit(126)
    sys.exit(subprocess.run(args).returncode)
elif name == "busctl":
    if state["proxy"]:
        # Much output after the match: a pipeline to "grep -q" would lose it.
        print("{PROXY}  - - (activatable)")
        print("\\n".join(f"org.example.Filler{{n}}  - -" for n in range(20000)))
    else:
        print("org.freedesktop.DBus  - -")
elif name == "dbus-send":
    print('   string "org.freedesktop.DBus"')
elif name == "pgrep":
    if state["running"]:
        state["running"] -= 1
        save()
        sys.exit(0)
    sys.exit(1)
"""
TOOLS = ("kdialog", "ldd", "pkexec", "busctl", "dbus-send", "flatpak", "pgrep", "systemctl", "notify-send")


class Failure(Exception):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise Failure(message)


class World:
    """A home directory, a system tree and an extracted release."""

    def __init__(self, directory: Path, package: Path | None) -> None:
        # A space in every path, to catch missing quotes.
        self.base = directory / "a world"
        self.home = self.base / "home"
        self.sysroot = self.base / "system"
        self.state_file = self.base / "world.json"
        self.package = self.base / "release"
        self.home.mkdir(parents=True)
        (self.sysroot / "usr/lib/qt6/plugins/plasmacalendarplugins").mkdir(parents=True)
        if package:
            shutil.copytree(package, self.package)
        else:
            self.make_package()
        tools = self.base / "tools"
        tools.mkdir()
        for tool in TOOLS:
            (tools / tool).write_text(STAND_IN)
            (tools / tool).chmod(0o755)
        qt = self.base / "libQt6Core.so.6.11.0"
        qt.touch()
        self.state = {"calls": [], "shown": [], "answers": [], "qt": str(qt), "missing": "",
                      "proxy": True, "running": 0, "refuse_root": False}
        self.tools = tools

    def make_package(self) -> None:
        files = {
            "files/thunderbird-calendar-native-host": "#!/bin/sh\nexit 0\n",
            "files/thunderbird-plasma-calendar.xpi": "xpi",
            "files/plugins/plasmacalendarplugins/thunderbirdcalendar.so": "plugin",
            "files/plugins/plasmacalendarplugins/ThunderbirdCalendarConfig.qml": "config",
            "files/qml/org/kde/ThunderbirdCalendarPlugin/qmldir": "qmldir",
            "files/qml/org/kde/ThunderbirdCalendarPlugin/libthunderbirdcalendarconfig.so": "module",
            "files/qml/org/kde/ThunderbirdCalendarPlugin/src/ThunderbirdCalendarConfig.qml": "config",
            "BUILD-INFO": f"version=0.0.0\narch={os.uname().machine}\nqt=6.8.2\n",
        }
        for name, content in files.items():
            path = self.package / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
        (self.package / "files/thunderbird-calendar-native-host").chmod(0o755)
        shutil.copy(ROOT / "installer/install.sh", self.package / "install.sh")

    def profile(self, root: str, name: str, installs: str | None = None, others: tuple[str, ...] = ()) -> Path:
        """Adds a Thunderbird root with a profile, plus unused ones."""
        directory = self.home / root
        directory.mkdir(parents=True, exist_ok=True)
        ini = "[General]\nStartWithLastProfile=1\n"
        for number, profile in enumerate((*others, name)):
            (directory / profile).mkdir(exist_ok=True)
            (directory / profile / "prefs.js").touch()
            # As in real files, the "Default=1" of profiles.ini can point elsewhere.
            default = "Default=1\n" if number == 0 else ""
            ini += f"\n[Profile{number}]\nName={profile}\nIsRelative=1\nPath={profile}\n{default}"
        (directory / "profiles.ini").write_text(ini)
        (directory / "installs.ini").write_text(f"[ABC123]\nDefault={installs or name}\nLocked=1\n")
        return directory / name

    def run(self, *answers: tuple, argument: str | None = None, expect_exit: int = 0) -> list:
        """Runs the installer with these dialog answers; returns what it showed."""
        self.state.update(calls=[], shown=[], answers=[list(answer) for answer in answers])
        self.state_file.write_text(json.dumps(self.state))
        problem = Path(str(self.state_file) + ".problem")
        problem.unlink(missing_ok=True)
        environment = {
            "PATH": f"{self.tools}{os.pathsep}{os.environ['PATH']}",
            "HOME": str(self.home),
            "TBCAL_SYSROOT": str(self.sysroot),
            "FAKE_WORLD": str(self.state_file),
            "DBUS_SESSION_BUS_ADDRESS": f"unix:path={self.base}/no-session-bus",
        }
        command = ["bash", str(self.package / "install.sh")] + ([argument] if argument else [])
        completed = subprocess.run(command, env=environment, capture_output=True, text=True, timeout=120)
        result = json.loads(self.state_file.read_text())
        self.state["running"] = result["running"]
        self.calls = result["calls"]
        if problem.exists():
            raise Failure(problem.read_text())
        require(completed.returncode == expect_exit,
                f"exit status {completed.returncode}, expected {expect_exit}: {completed.stderr}{result['shown']}")
        require(not result["answers"], f"dialogs that never appeared: {result['answers']}; shown: {result['shown']}")
        require(not completed.stderr, f"unexpected errors: {completed.stderr}")
        return result["shown"]

    def files(self) -> set[str]:
        """Everything in the home directory and system tree, except Thunderbird's ini files."""
        return {str(path.relative_to(self.base)) for top in (self.home, self.sysroot)
                for path in top.rglob("*") if path.is_file() and path.suffix != ".ini" and path.name != "prefs.js"}


USER_FILES = {
    "home/.local/lib/thunderbird-plasma-calendar/thunderbird-calendar-native-host",
    "home/.local/lib/qt6/plugins/plasmacalendarplugins/thunderbirdcalendar.so",
    "home/.local/lib/qt6/plugins/plasmacalendarplugins/ThunderbirdCalendarConfig.qml",
    "home/.local/lib/qt6/qml/org/kde/ThunderbirdCalendarPlugin/qmldir",
    f"home/.mozilla/native-messaging-hosts/{HOST}.json",
    "home/.config/plasma-workspace/env/thunderbird-plasma-calendar.sh",
    "home/.local/share/thunderbird-plasma-calendar/thunderbird-plasma-calendar.xpi",
}
SCOPE_USER = ("radiolist", "for:", "user")
SCOPE_SYSTEM = ("radiolist", "for:", "system")
READY = ("yesno", "Ready to install", True)


def chosen(answer: str) -> tuple:
    return ("radiolist", "Which Thunderbird profile", answer)


def user_install_and_uninstall(world: World) -> None:
    profile = world.profile(".config/thunderbird", "work.default-release", others=("old.default",))
    world.profile(".thunderbird", "legacy")
    shown = world.run(SCOPE_USER, chosen("0"), READY)
    radio = next(entry for entry in shown if "Which Thunderbird profile" in entry[1])
    labels = radio[2:]
    require(labels[:3] == ["0", "Thunderbird: work.default-release (in use)", "on"],
            f"the profile that installs.ini names should be first and selected: {labels}")
    require("Thunderbird: old.default" in labels and "Thunderbird: legacy (in use)" in labels,
            f"every profile should be offered: {labels}")
    files = world.files()
    require(USER_FILES <= files, f"missing after installing: {USER_FILES - files}")
    installed_xpi = profile / "extensions" / f"{EXTENSION}.xpi"
    require(installed_xpi.read_bytes() == (world.package / "files/thunderbird-plasma-calendar.xpi").read_bytes(),
            "the extension was not copied into the profile")
    require(not (profile / "user.js").exists(), "a native profile needs no preferences")
    manifest = json.loads((world.home / f".mozilla/native-messaging-hosts/{HOST}.json").read_text())
    host = world.home / ".local/lib/thunderbird-plasma-calendar/thunderbird-calendar-native-host"
    require(manifest["path"] == str(host) and os.access(host, os.X_OK), f"wrong host path: {manifest}")
    require(manifest["allowed_extensions"] == [EXTENSION] and manifest["name"] == HOST, f"wrong manifest: {manifest}")
    require("Log out" in shown[-1][-1], f"no log-out advice: {shown}")

    # The environment file puts the plugin on Plasma's search path, keeping what was there.
    env = world.home / ".config/plasma-workspace/env/thunderbird-plasma-calendar.sh"
    paths = subprocess.run(["bash", "-c", '. "$1"; echo "$QT_PLUGIN_PATH"; echo "$QML_IMPORT_PATH"', "-", str(env)],
                           env={"HOME": str(world.home), "PATH": os.environ["PATH"], "QT_PLUGIN_PATH": "/before"},
                           capture_output=True, text=True, check=True).stdout.splitlines()
    require(paths == [f"{world.home}/.local/lib/qt6/plugins:/before", f"{world.home}/.local/lib/qt6/qml"],
            f"wrong search paths: {paths}")

    # Installing again replaces the files, including ones a newer release dropped.
    dropped = world.package / "files/qml/org/kde/ThunderbirdCalendarPlugin/dropped"
    dropped.write_text("x")
    again = ("menu", "is installed", "install")
    world.run(again, SCOPE_USER, chosen("0"), READY)
    installed = world.home / ".local/lib/qt6/qml/org/kde/ThunderbirdCalendarPlugin/dropped"
    require(installed.exists(), "a new file was not installed")
    dropped.unlink()
    world.run(again, SCOPE_USER, chosen("0"), READY)
    require(not installed.exists(), "a file of the earlier installation was left behind")

    cache = world.home / ".cache/plasma-thunderbird-calendar"
    cache.mkdir(parents=True)
    (cache / "events.json").write_text("{}")
    world.run(("menu", "is installed", "uninstall"), ("yesno", "Remove", True), ("yesno", "calendar data", None))
    require(world.files() == {"home/.cache/plasma-thunderbird-calendar/events.json"},
            f"left after uninstalling: {world.files()}")
    world.run(SCOPE_USER, chosen("none"), READY)
    world.run(("menu", "is installed", "uninstall"), ("yesno", "Remove", True), ("yesno", "calendar data", True))
    require(world.files() == set(), f"left after uninstalling with the data: {world.files()}")


def flatpak_profile(world: World) -> None:
    profile = world.profile(f".var/app/{FLATPAK}/.thunderbird", "flat.default")
    (profile / "user.js").write_text('user_pref("mail.example", 1);\n')
    world.state["proxy"] = False
    shown = world.run(SCOPE_USER, chosen("0"),
                      ("warningcontinuecancel", "xdg-native-messaging-proxy is not installed", True),
                      READY, ("yesno", "two changes", True))
    require(any("Flatpak Thunderbird: flat.default (in use)" in entry for entry in shown), f"not labelled: {shown}")
    require(["flatpak", "override", "--user", f"--talk-name={PROXY}", FLATPAK] in world.calls,
            f"no permission was granted: {world.calls}")
    preferences = (profile / "user.js").read_text()
    require(f'user_pref("{PREF}", 2);' in preferences and "mail.example" in preferences,
            f"wrong user.js: {preferences}")

    world.run(("menu", "is installed", "install"), SCOPE_USER, chosen("0"),
              ("warningcontinuecancel", "not installed", True), READY, ("yesno", "two changes", True))
    require((profile / "user.js").read_text().count(PREF) == 1, "the preference was added twice")

    world.run(("menu", "is installed", "uninstall"), ("yesno", "Remove", True))
    require((profile / "user.js").read_text() == 'user_pref("mail.example", 1);\n',
            f"user.js was not restored: {(profile / 'user.js').read_text()}")
    require(["flatpak", "override", "--user", f"--no-talk-name={PROXY}", FLATPAK] in world.calls,
            f"the permission was not withdrawn: {world.calls}")
    require(not (profile / "extensions" / f"{EXTENSION}.xpi").exists(), "the extension was left in the profile")


def flatpak_with_proxy_and_declined_setup(world: World) -> None:
    profile = world.profile(f".var/app/{FLATPAK}/config/thunderbird", "flat.default")
    shown = world.run(SCOPE_USER, chosen("0"), READY, ("yesno", "two changes", None))
    require(not (profile / "user.js").exists() and not any(call[0] == "flatpak" and "override" in call
                                                           for call in world.calls),
            "declined changes were made")
    require("skipped" in shown[-1][1], f"the summary should say that setup was skipped: {shown[-1]}")


def system_install(world: World) -> None:
    profile = world.profile(".config/thunderbird", "p.default-release")
    # A manifest left over from a manual setup would hide the system one.
    stale = world.home / f".mozilla/native-messaging-hosts/{HOST}.json"
    stale.parent.mkdir(parents=True)
    stale.write_text("{}")
    (world.sysroot / "usr/lib64/mozilla").mkdir(parents=True)

    world.state["refuse_root"] = True
    world.run(SCOPE_SYSTEM, chosen("0"), READY, expect_exit=1)
    require(not (profile / "extensions").exists(), "nothing should be installed without the password")

    world.state["refuse_root"] = False
    world.run(SCOPE_SYSTEM, chosen("0"), READY, ("yesno", "Restart Plasma", True))
    require(any(call[0] == "pkexec" and call[-1] == "--system-install" for call in world.calls), "pkexec was not used")
    require(["systemctl", "--user", "restart", "plasma-plasmashell.service"] in world.calls, "Plasma not restarted")
    expected = {
        "system/usr/local/lib/thunderbird-plasma-calendar/thunderbird-calendar-native-host",
        "system/usr/lib/qt6/plugins/plasmacalendarplugins/thunderbirdcalendar.so",
        "system/usr/lib/qt6/qml/org/kde/ThunderbirdCalendarPlugin/qmldir",
        f"system/usr/lib/mozilla/native-messaging-hosts/{HOST}.json",
        f"system/usr/lib64/mozilla/native-messaging-hosts/{HOST}.json",
        "system/usr/local/share/thunderbird-plasma-calendar/thunderbird-plasma-calendar.xpi",
    }
    require(expected <= world.files(), f"missing: {expected - world.files()}")
    require(not stale.exists(), "the user manifest still hides the system one")
    require(not (world.home / ".local/lib").exists(), "a system install put components in the home directory")

    world.run(("menu", "is installed", "uninstall"), ("yesno", "Remove", True))
    require(world.files() == set(), f"left after uninstalling: {world.files()}")


AGAIN = ("menu", "is installed", "install")
SYSTEM_PLUGIN = "system/usr/lib/qt6/plugins/plasmacalendarplugins/thunderbirdcalendar.so"
USER_PLUGIN = "home/.local/lib/qt6/plugins/plasmacalendarplugins/thunderbirdcalendar.so"
USER_MANIFEST = f"home/.mozilla/native-messaging-hosts/{HOST}.json"
NO_RESTART = ("yesno", "Restart Plasma", None)


def switching_between_the_scopes(world: World) -> None:
    world.profile(".config/thunderbird", "p.default-release")
    world.run(SCOPE_USER, chosen("0"), READY)

    # To all users, keeping the own copy: it stays in use, manifest and all.
    world.run(AGAIN, SCOPE_SYSTEM, ("yesno", "installed for you only", None), chosen("0"), READY, NO_RESTART)
    require({USER_PLUGIN, USER_MANIFEST, SYSTEM_PLUGIN} <= world.files(), f"a kept copy was touched: {world.files()}")

    # And removing it.
    shown = world.run(AGAIN, SCOPE_SYSTEM, ("yesno", "installed for you only", True), chosen("0"), READY, NO_RESTART)
    require(any("Removes the other copy" in entry[-1] for entry in shown if entry[0] == "yesno"),
            f"the summary should say so: {shown}")
    files = world.files()
    require(SYSTEM_PLUGIN in files and not any(name.startswith("home/.local/lib") or "plasma-workspace" in name
                                               or name == USER_MANIFEST for name in files),
            f"the own copy was not removed: {files}")

    # Back to the own copy, removing the one for all users.
    world.run(AGAIN, SCOPE_USER, ("yesno", "installed for all users", True), chosen("0"), READY)
    files = world.files()
    require({USER_PLUGIN, USER_MANIFEST} <= files and not any(name.startswith("system/usr/") and "hunderbird" in name
                                                              for name in files),
            f"the copy for all users was not removed: {files}")
    require(any(call[0] == "pkexec" and call[-1] == "--system-uninstall" for call in world.calls), "pkexec not used")


def changing_the_profile(world: World) -> None:
    old = world.profile(f".var/app/{FLATPAK}/.thunderbird", "flat.default")
    (old / "user.js").write_text('user_pref("mail.example", 1);\n')
    world.run(SCOPE_USER, chosen("0"), READY, ("yesno", "two changes", True))
    new = world.profile(".config/thunderbird", "native.default-release")
    holds = lambda profile: (profile / "extensions" / f"{EXTENSION}.xpi").exists()

    question = ("yesno", "The extension is also in", None)
    world.run(AGAIN, SCOPE_USER, chosen("0"), question, READY)
    require(holds(old) and holds(new), "declining keeps the old profile as it was")
    require(PREF in (old / "user.js").read_text(), "declining keeps its settings")

    world.run(AGAIN, SCOPE_USER, chosen("0"), ("yesno", "The extension is also in", True), READY)
    require(holds(new) and not holds(old), "the extension should only be in the chosen profile")
    require((old / "user.js").read_text() == 'user_pref("mail.example", 1);\n',
            f"the old profile keeps the Flatpak setting: {(old / 'user.js').read_text()}")
    require(["flatpak", "override", "--user", f"--no-talk-name={PROXY}", FLATPAK] in world.calls,
            "the permission the old profile needed was not withdrawn")


def set_version(world: World, version: str) -> None:
    info = world.package / "BUILD-INFO"
    lines = [f"version={version}" if line.startswith("version=") else line for line in info.read_text().splitlines()]
    info.write_text("\n".join(lines) + "\n")


def versions_and_downgrades(world: World) -> None:
    world.profile(".config/thunderbird", "p.default-release")
    recorded = world.home / ".local/share/thunderbird-plasma-calendar/version"
    set_version(world, "1.9.0")
    shown = world.run(SCOPE_USER, chosen("0"), READY)
    require("1.9.0" in shown[0][1] and "1.9.0 is installed" in shown[-1][-1], f"the version is not shown: {shown}")
    require(recorded.read_text() == "1.9.0\n", "the version was not recorded")

    # Versions compare as numbers, not as text.
    set_version(world, "1.10.0")
    shown = world.run(AGAIN, SCOPE_USER, chosen("0"), READY)
    require("version 1.9.0 for you only" in shown[0][1] and "This archive holds version 1.10.0" in shown[0][1],
            f"the menu should name both versions: {shown[0]}")
    require(any("updates 1.9.0" in entry[-1] for entry in shown), f"not called an update: {shown}")

    set_version(world, "1.2.0")
    world.run(AGAIN, SCOPE_USER, ("warningcontinuecancel", "older version 1.2.0", None))
    require(recorded.read_text() == "1.10.0\n", "cancelling the downgrade changed something")
    world.run(AGAIN, SCOPE_USER, ("warningcontinuecancel", "older version 1.2.0", True), chosen("0"), READY)
    require(recorded.read_text() == "1.2.0\n", "the downgrade was not made")

    # A newer copy in the other place counts too.
    set_version(world, "1.1.0")
    world.run(AGAIN, SCOPE_SYSTEM, ("warningcontinuecancel", "Version 1.2.0 is installed", None))

    # The first release recorded no version.
    recorded.unlink()
    shown = world.run(("menu", "version 0.9.1 for you only", None))


def own_profile_folder_and_running_thunderbird(world: World) -> None:
    elsewhere = world.home / "my profiles/portable"
    elsewhere.mkdir(parents=True)
    (elsewhere / "prefs.js").touch()
    world.state["running"] = 2
    world.run(SCOPE_USER, chosen("manual"),
              ("getexistingdirectory", "", str(world.home)),
              ("warningcontinuecancel", "not a Thunderbird profile", True),
              ("getexistingdirectory", "", str(elsewhere)),
              READY,
              ("warningcontinuecancel", "Thunderbird is running", True),
              ("warningcontinuecancel", "Thunderbird is running", True))
    require((elsewhere / "extensions" / f"{EXTENSION}.xpi").exists(), "not installed into the chosen folder")


def unsuitable_systems(world: World) -> None:
    def refused(text: str) -> None:
        shown = world.run(expect_exit=1)
        require(shown and text in shown[-1][1], f"expected an error about {text!r}: {shown}")
        require(world.files() <= before, f"something was installed: {world.files() - before}")

    before = world.files()
    world.state["missing"] = "libKF6ConfigCore.so.6 => not found"
    refused("libKF6ConfigCore")
    world.state["missing"] = ""
    newer = world.state["qt"]
    old = world.base / "libQt6Core.so.6.7.3"
    old.touch()
    world.state["qt"] = str(old)
    refused("or newer")
    world.state["qt"] = newer
    # Every library is there, but the loader refuses the program.
    host = world.package / "files/thunderbird-calendar-native-host"
    working = host.read_bytes()
    host.write_text("#!/bin/sh\necho 'error due to GNU_PROPERTY_1_NEEDED_INDIRECT_EXTERN_ACCESS' >&2\nexit 127\n")
    refused("INDIRECT_EXTERN_ACCESS")
    host.write_bytes(working)
    info = world.package / "BUILD-INFO"
    text = info.read_text()
    info.write_text(text.replace(f"arch={os.uname().machine}", "arch=pdp11"))
    refused("pdp11")
    info.write_text(text)
    (world.sysroot / "etc").mkdir(exist_ok=True)
    (world.sysroot / "etc/os-release").write_text("ID=nixos\n")
    before = world.files()
    refused("NixOS")


def cancelling_changes_nothing(world: World) -> None:
    world.profile(".config/thunderbird", "p.default-release")
    before = world.files()
    for answers in ([("radiolist", "for:", None)], [SCOPE_USER, ("radiolist", "profile", None)],
                    [SCOPE_USER, chosen("0"), ("yesno", "Ready", None)]):
        world.run(*answers)
        require(world.files() == before, f"cancelling changed files: {world.files() - before}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--package", type=Path, help="a release archive to test")
    options = parser.parse_args()
    tests = (user_install_and_uninstall, flatpak_profile, flatpak_with_proxy_and_declined_setup, system_install,
             switching_between_the_scopes, changing_the_profile, versions_and_downgrades,
             own_profile_folder_and_running_thunderbird, unsuitable_systems, cancelling_changes_nothing)
    with tempfile.TemporaryDirectory(prefix="tb-calendar-installer-test-") as temporary:
        directory = Path(temporary)
        package = None
        if options.package:
            with tarfile.open(options.package) as archive:
                archive.extractall(directory / "extracted", filter="data")
            package = next((directory / "extracted").iterdir())
        for test in tests:
            work = directory / test.__name__
            work.mkdir()
            try:
                test(World(work, package))
            except Failure as failure:
                print(f"Installer test failed in {test.__name__}: {failure}", file=sys.stderr)
                return 1
    print("Installer test passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
