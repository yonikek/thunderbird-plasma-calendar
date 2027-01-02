# Thunderbird Calendar for KDE Plasma

<img width="2085" height="1011" alt="Thunderbird calendars in the Plasma Digital Clock" src="https://github.com/user-attachments/assets/3ae24623-3175-4b41-9679-12a62800785b" />

A read-only bridge that makes calendars configured in Mozilla Thunderbird available in the KDE Plasma 6 Digital Clock. It uses Plasma's `CalendarEvents` plugin API, appears alongside other calendar providers, and does not require Akonadi or modify Plasma itself.

**GPL-2.0-or-later** · Pre-1.0 release · current version in [`VERSION`](VERSION)

> **AI disclosure**
>
> This project is developed with extensive use of AI agents (large-language-model coding assistants). Much of the code, the tests and the documentation was written or modified by them. Review the code before relying on it, especially because the Thunderbird add-on runs with broad privileges (see below), and verify behaviour on your own system.

> **Important compatibility and security notes**
>
> - The Thunderbird add-on uses an Experiment API to access Thunderbird's internal calendar interfaces. Thunderbird grants Experiment API add-ons broad, effectively unrestricted access to Thunderbird and your computer. Install it only when you trust the source.
> - Only the latest stable Thunderbird release is tested. Internal calendar APIs can change between releases; older releases, ESR, Beta, Daily/Nightly and downstream-patched builds are not covered by the regular test policy.
> - Some Plasma Workspace versions have an upstream `DaysModel` performance and stability issue when a calendar provider emits many `eventRemoved()` notifications. Changing calendar selection can trigger a large removal burst and cause high memory use or a Plasma Shell crash. See [KDE Bug 526769](https://bugs.kde.org/show_bug.cgi?id=526769) and [KDE Bug 523046](https://bugs.kde.org/show_bug.cgi?id=523046). This project does not patch that Plasma behaviour.

## Features

- Reads calendars and events from Thunderbird and displays them in the Plasma Digital Clock agenda.
- Uses Thunderbird calendar observers for incremental event additions, edits, removals and moves; ordinary changes do not require a complete calendar query.
- Keeps a local snapshot and append-only journal so Plasma can display the last synchronised events while Thunderbird is closed.
- Recovers from interrupted writes, missed D-Bus notifications and native-host restarts.
- Supports floating iCalendar times, UTC timestamps, timezone-qualified times, all-day events, recurring events and recurrence exceptions.
- Allows calendar selection and stale-event visibility to be configured in the Plasma Calendar Events settings.
- Supports native Thunderbird, NixOS packaging and Flatpak Thunderbird through `xdg-native-messaging-proxy`.

## How it works

A Thunderbird add-on reads your calendars and reports changes to a small native-messaging host. The host keeps a verified snapshot and an append-only journal in your cache directory and announces each new revision over the session bus without any event content. A Plasma `CalendarEvents` plugin reads that cache and publishes the events to the Digital Clock agenda, also while Thunderbird is closed. The complete design, including recovery behaviour, is described in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

### Event and time handling

- Timed events with UTC or timezone-qualified values are exported as instants and displayed in the system's local timezone.
- Floating iCalendar DATE-TIME values are interpreted in the system's local timezone. Ordinary floating times retain their wall-clock fields; a time inside a spring-forward gap is shifted forward by the size of the timezone transition, matching Thunderbird (including half-hour transitions). An ambiguous autumn time retains its displayed clock fields.
- All-day events use date-only values and exclusive end dates.
- Multi-day events are shown on every day they span. A Calendar Events setting lists them on their first day only instead.
- Event moves are represented as removal of the old date-specific identity and insertion of the new one.
- Tasks are mapped to Plasma Todo items on a best-effort basis. Alarms, attendees, attachments and full recurrence metadata are not exposed to Plasma.

## Requirements

- Linux and KDE Plasma 6.
- C++20 compiler, CMake 3.21 or newer, Ninja and Python 3.
- Qt 6.5 or newer: Core, DBus and Qml.
- KDE Frameworks 6.0 or newer: KCoreAddons, KDeclarative and KConfig.
- Extra CMake Modules 6.0 or newer.

Use Qt 6 and KF6 packages, not Qt 5 or KF5.

**Thunderbird compatibility:** the add-on manifest declares Thunderbird 128.0 as its minimum install version, but this is not a promise that every intervening release is compatible. The regular test target is the latest stable Thunderbird release only.

Running the test suite additionally needs Node.js; see [Development](docs/DEVELOPMENT.md).

### Build dependencies

Arch Linux:

```sh
sudo pacman -S --needed base-devel cmake ninja extra-cmake-modules python \
  qt6-base qt6-declarative kcoreaddons kdeclarative kconfig
```

Debian-family distributions (package names vary by release):

```sh
sudo apt install build-essential cmake ninja-build extra-cmake-modules python3 \
  qt6-base-dev qt6-declarative-dev \
  libkf6coreaddons-dev libkf6declarative-dev libkf6config-dev
```

## Install from a release

Each [release](https://github.com/yonikek/thunderbird-plasma-calendar/releases) has a `.tar.gz` archive with the compiled components and a graphical installer. Extract it, then double-click `install.sh` and choose **Execute**, or run `./install.sh` in a terminal. Run it as your normal user.

The installer asks whether to install the Plasma plugin and the native host for you or for all users, and which Thunderbird profile gets the extension. For Flatpak Thunderbird it checks for `xdg-native-messaging-proxy` and offers to make the two changes described under [Flatpak Thunderbird](#flatpak-thunderbird). Run it again to update or uninstall: it shows the installed version, warns before installing an older one, and offers to remove a copy installed the other way (for you or for all users) and the extension from a profile you no longer use.

- After installing for yourself only, log out and back in. The installer adds the plugin to Plasma's search path with a script in `~/.config/plasma-workspace/env/`.
- It needs `kdialog`, x86_64, and Qt 6 and KDE Frameworks 6 at least as new as Debian 13's. The binaries do not run on NixOS; use the [flake](#nixos) there.

## Build and install

### Build from source

System-wide installation:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build --parallel
sudo cmake --install build
```

User-prefix installation:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build --parallel
cmake --install build
```

The install contains the Plasma CalendarEvents plugin, the native-messaging host, its Mozilla host manifest and the Thunderbird XPI. If Plasma does not discover a user-prefix plugin, add the directory containing `plasmacalendarplugins/` (for example, `~/.local/lib/qt6/plugins`) to `QT_PLUGIN_PATH` for the Plasma session and restart Plasma.

### Install in native Thunderbird

Register the installed host manifest as your normal user. For a system installation:

```sh
mkdir -p ~/.mozilla/native-messaging-hosts
ln -sf /usr/share/mozilla/native-messaging-hosts/org.kde.plasma.thunderbird_calendar.json \
  ~/.mozilla/native-messaging-hosts/
```

For a user-prefix installation, replace `/usr` with `$HOME/.local`. The manifest contains the host executable's absolute path; do not move the executable independently of the package.

In Thunderbird, open **Add-ons and Themes → Extensions → gear menu → Install Add-on From File** and select `thunderbird-plasma-calendar.xpi` (normally under `/usr/share/thunderbird-plasma-calendar/`). Restart Thunderbird and allow the initial calendar refresh to finish.

The generated XPI is unsigned. Permanent installation of an unsigned add-on depends on the Thunderbird build and its signing or sideloading policy.

### NixOS

The flake provides a package and a NixOS module. To build the package:

```sh
nix build
```

Enable the module in your NixOS configuration:

```nix
programs.thunderbird-plasma-calendar.enable = true;
```

To use a different build, such as the flake's own package (built against the nixpkgs revision pinned in its `flake.lock`) or a modified one, set `programs.thunderbird-plasma-calendar.package`.

Apply the configuration with `sudo nixos-rebuild switch`. The package is exposed in the system profile under `/run/current-system/sw/`. For native Thunderbird, register its host manifest:

```sh
mkdir -p ~/.mozilla/native-messaging-hosts
ln -sf /run/current-system/sw/share/mozilla/native-messaging-hosts/org.kde.plasma.thunderbird_calendar.json \
  ~/.mozilla/native-messaging-hosts/
```

Install the XPI from `/run/current-system/sw/share/thunderbird-plasma-calendar/`.

### Flatpak Thunderbird

Flatpak Thunderbird needs a host-side native-messaging proxy because it cannot directly execute host binaries or read host native-messaging manifests. This project supports [`xdg-native-messaging-proxy`](https://github.com/flatpak/xdg-native-messaging-proxy). The proxy forwards native-messaging connections to the host over session D-Bus; this weakens the sandbox boundary, so install and configure it only if you trust the host integration.

Install `xdg-native-messaging-proxy` using your distribution or its upstream instructions. The proxy is D-Bus activated. Confirm that it is available:

```sh
busctl --user list | grep NativeMessagingProxy
```

The proxy searches standard Mozilla native-messaging host locations. The package installs its manifest under `share/mozilla/native-messaging-hosts/`; link it into a location searched by the proxy if needed. For a typical system installation:

```sh
sudo mkdir -p /usr/lib/mozilla/native-messaging-hosts
sudo ln -sf /usr/share/mozilla/native-messaging-hosts/org.kde.plasma.thunderbird_calendar.json \
  /usr/lib/mozilla/native-messaging-hosts/
```

Use `/usr/lib64` where appropriate. A per-user location such as `~/.mozilla/native-messaging-hosts` or `$XDG_CONFIG_HOME/mozilla/native-messaging-hosts` can also be used. Do not put the host manifest inside the Flatpak data directory; the proxy must be able to find and execute the host binary on the host system.

For NixOS, the module can install and configure the proxy service:

```nix
services.flatpak.enable = true;
programs.thunderbird-plasma-calendar = {
  enable = true;
  flatpakProxy.enable = true;
  # flatpakProxy.extraHostLocations = [ "/some/other/manifest/dir" ];
};
```

The module sets `XNMP_HOST_LOCATIONS` to include the usual user and system directories and this package's manifest location. It also starts the proxy as a user service. Apply and check the configuration:

```sh
sudo nixos-rebuild switch
systemctl --user status xdg-native-messaging-proxy
busctl --user list | grep NativeMessagingProxy
```

Grant the Flatpak permission to talk to the proxy (adjust the application ID for another Thunderbird channel):

```sh
flatpak override --user --talk-name=org.freedesktop.NativeMessagingProxy \
  org.mozilla.thunderbird
```

In Thunderbird's `about:config`, create or set this integer preference:

```text
widget.use-xdg-desktop-portal.native-messaging-proxy = 2
```

`2` enables automatic detection. Install the XPI through **Add-ons and Themes → Extensions → gear menu → Install Add-on From File**, then fully restart Thunderbird. Check proxy logs with:

```sh
journalctl --user -u xdg-native-messaging-proxy -n 50
```

## Configuration

### Thunderbird extension settings

The extension options page controls the export window. **Show advanced settings** exposes:

- **Event details:** export descriptions (default on) and locations (default off). Locations are stored for potential future use but are not currently displayed by the Plasma provider.
- **Cancelled and declined:** cancelled events and tasks, and meetings that you declined, are hidden by default; each can be switched off. A meeting counts as declined when your reply to it is No, whether you were invited or organised it. That needs the invitation or the organiser to carry the address of the identity that the calendar uses; each calendar holding a copy of a meeting has its own reply.
- **Tasks:** exported by default. While they are, tasks without a date are included on the day they were created (default on; a task whose data records no creation date is left out), and completed tasks can be included too (default off).
- **Text truncation:** descriptions are truncated by default; location truncation is off by default. Each has an independent limit from 1 to 1000 characters.
- **Calendar query timeout:** 60 seconds per 30-day query by default; configurable from 5 to 300 seconds.
- **Debug logging:** off by default. When enabled, refresh and native-host timings are written to Thunderbird's Error Console (Ctrl+Shift+J).

Settings save automatically. Numeric values are clamped to their supported ranges.

### Plasma calendar settings

Right-click the Digital Clock and open **Configure Digital Clock → Calendar Events**.

- **Failed calendar refreshes:** **Show the last synchronised events** is enabled by default. Disable it to hide events from calendars currently marked stale. This changes display only; it does not delete cached events.
- **Multi-day events:** **Show on every day of the event** is enabled by default. Disable it to list an event only on its first day; an event that began before the days shown then does not appear.
- **Thunderbird calendars:** select which Thunderbird calendars are displayed. Calendars that appear later are shown too, until you change which calendars are selected and apply it; from then on a new one stays unticked until you select it.

These settings are stored by Plasma, independently of Thunderbird's own calendar selection.

## Cache, privacy and profile behaviour

The persistent cache normally lives at `~/.cache/plasma-thunderbird-calendar/` (or `$XDG_CACHE_HOME/plasma-thunderbird-calendar/`):

```text
plasma-thunderbird-calendar/
├── events.json       # Last compacted snapshot
└── events.journal    # Changes since that snapshot
```

The cache directory is restricted to the user (0700), and the files are restricted to the user (0600). The native-host lock normally lives at `$XDG_RUNTIME_DIR/plasma-thunderbird-calendar/native-host.lock`, falling back to `$XDG_CONFIG_HOME/plasma-thunderbird-calendar/native-host.lock` if the runtime directory is unavailable.

Only one Thunderbird profile per Unix user can use the integration at a time, including across native, Flatpak and NixOS installations. Close the first Thunderbird instance completely before switching profiles. If another profile owns the lock, the second instance reports the conflict and retries synchronisation with bounded backoff.

The cache is **not encrypted** and contains exported event data, including descriptions when enabled. Protect your user account and consider this before exporting sensitive calendars. If the cache is removed while the host is running, the host writes it again with the next change or refresh; to remove the exported data, stop Thunderbird first.

## Troubleshooting

- **No events:** first look at **Status** on the extension's options page in Thunderbird. It shows whether the native host is connected, when events were last exported and the last error. If it is connected and exporting, the problem is on the Plasma side; otherwise enable **Enable debug logs**, inspect Thunderbird's Error Console and check the host as below.
- **The native host does not start:** its path is the `path` entry of `org.kde.plasma.thunderbird_calendar.json`, in `~/.mozilla/native-messaging-hosts/` or `/usr/lib/mozilla/native-messaging-hosts/`. Run that program in a terminal with `< /dev/null` after it, followed by `echo $?`. It should print `0` and nothing else. A message about a library or a symbol means that the binary does not suit your system: update to the latest release, or build from source.
- **Payload too large:** native messaging is limited to 32 MiB per frame. Reduce the export window, disable description/location export or enable truncation. Both the extension and host enforce the limit. The cache file `events.json` has a limit of its own, 64 MiB; a snapshot above it is rejected with `SNAPSHOT_TOO_LARGE`, and the same remedies apply.
- **No calendars in Plasma settings:** start Thunderbird, wait for an initial snapshot, then reopen the Calendar Events settings or select **Refresh list**.
- **Another profile is active:** close the other Thunderbird instance completely. Only one profile per Unix user can own the native-host lock.
- **Native host not found:** check that the manifest is installed in a directory searched by Thunderbird and that its executable path exists and is executable.
- **Flatpak cannot connect:** check the proxy on the session bus, the host manifest search path, the Flatpak `--talk-name=org.freedesktop.NativeMessagingProxy` permission and the Gecko preference value `2`.
- **Plasma-side diagnostics:** the provider is silent by default apart from warnings; see [Plasma-side logs](docs/DIAGNOSTICS.md#plasma-side-logs) to enable the `org.kde.thunderbirdcalendar` logging category.
- **Plasma does not list the provider:** confirm that the plugin is installed under a Qt 6 `plasmacalendarplugins` directory and restart Plasma.

For the native host's phase timings, the Plasma provider's logging category and what to capture after a Plasma Shell crash, see [Diagnostics](docs/DIAGNOSTICS.md).

## Known limitations

- The integration is read-only. It does not create, edit, delete or RSVP to Thunderbird events.
- Only events inside the configured export window are included.
- Only the latest stable Thunderbird release is tested. The Experiment API depends on internal interfaces that may change.
- Remote calendar updates depend on Thunderbird's own provider synchronisation; Thunderbird must be running to discover new server-side changes.
- Floating events inside a local spring-forward gap are shifted forward by the size of the timezone transition, matching Thunderbird. Repeated autumn times retain their wall-clock fields.
- Tasks are exported on a best-effort basis. Alarms, attendees, attachments and full recurrence metadata are not exposed to Plasma.
- Some providers may reject broad range queries or handle recurring events differently. The timeout bounds asynchronous stream reads but cannot interrupt synchronous provider work before a stream is returned; cancellation is best-effort.
- Event locations can be exported to the cache, but the current Plasma provider does not display them.
- The cache is unencrypted.
- On affected Plasma Workspace versions, bulk `eventRemoved()` notifications can trigger expensive `DaysModel` resets. This is an upstream Plasma issue tracked in [KDE Bug 526769](https://bugs.kde.org/show_bug.cgi?id=526769); this project does not currently implement a workaround.

## Documentation

- [Architecture](docs/ARCHITECTURE.md): components, synchronisation, journal and recovery.
- [Development](docs/DEVELOPMENT.md): building for development, versioning, tests and continuous integration.
- [Diagnostics](docs/DIAGNOSTICS.md): timing logs, Plasma-side logging and crash capture.

## License

This project is licensed under **GPL-2.0-or-later**. The complete GNU GPL version 2 text and the later-version grant are included in [`LICENSE`](LICENSE). C++, QML and JavaScript sources carry SPDX license identifiers.
