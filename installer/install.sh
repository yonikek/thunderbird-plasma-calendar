#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Graphical installer for the prebuilt release archive. It needs only bash,
# the usual command line tools and kdialog.
#
# Run it as your normal user. For a system-wide installation it runs itself
# again through pkexec, and that run only copies and removes system files.

set -euo pipefail

TITLE="Thunderbird Calendar for Plasma"
NAME=thunderbird-plasma-calendar
HOST_BINARY=thunderbird-calendar-native-host
HOST_NAME=org.kde.plasma.thunderbird_calendar
EXTENSION_ID=thunderbird-calendar-bridge@kde.org
XPI=thunderbird-plasma-calendar.xpi
PROXY_NAME=org.freedesktop.NativeMessagingProxy
PROXY_PREF=widget.use-xdg-desktop-portal.native-messaging-proxy
PREF_MARK="// Added by the $NAME installer"
FLATPAK_IDS=(org.mozilla.thunderbird org.mozilla.Thunderbird)

SRC=$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")
SELF=$SRC/$(basename -- "${BASH_SOURCE[0]}")
FILES=$SRC/files
# Prefix of every system path. Only the tests set it; pkexec drops it.
SYSROOT=${TBCAL_SYSROOT:-}

# ---------------------------------------------------------------- locations

# Where Qt looks for plugins or QML modules system-wide. $1 is "plugins" or "qml".
system_qt_dir() {
    local candidates=(/usr/lib/qt6 /usr/lib64/qt6 /usr/lib/x86_64-linux-gnu/qt6)
    local base query dir tool
    # Where Plasma's own calendar plugins are is the surest sign.
    for base in "${candidates[@]}"; do
        if [[ -d $SYSROOT$base/plugins/plasmacalendarplugins ]]; then
            echo "$SYSROOT$base/$1"
            return 0
        fi
    done
    query=QT_INSTALL_PLUGINS
    [[ $1 == qml ]] && query=QT_INSTALL_QML
    for tool in /usr/bin/qtpaths6 /usr/bin/qtpaths-qt6 /usr/lib/qt6/bin/qtpaths6 /usr/lib64/qt6/bin/qtpaths6; do
        if [[ -x $SYSROOT$tool ]] && dir=$("$SYSROOT$tool" --query "$query") && [[ -n $dir ]]; then
            echo "$SYSROOT$dir"
            return 0
        fi
    done
    return 1
}

# Sets the destinations for $1: "user" or "system".
set_scope() {
    SCOPE=$1
    if [[ $SCOPE == system ]]; then
        HOST_DIR=$SYSROOT/usr/local/lib/$NAME
        PLUGIN_DIR=$(system_qt_dir plugins) || return 1
        QML_DIR=$(system_qt_dir qml) || return 1
        STATE_DIR=$SYSTEM_STATE
        MANIFEST_DIRS=("$SYSROOT/usr/lib/mozilla/native-messaging-hosts")
        # Some distributions keep a separate lib64 tree and look there.
        if [[ -d $SYSROOT/usr/lib64/mozilla && ! $SYSROOT/usr/lib64 -ef $SYSROOT/usr/lib ]]; then
            MANIFEST_DIRS+=("$SYSROOT/usr/lib64/mozilla/native-messaging-hosts")
        fi
    else
        HOST_DIR=$HOME/.local/lib/$NAME
        PLUGIN_DIR=$HOME/.local/lib/qt6/plugins
        QML_DIR=$HOME/.local/lib/qt6/qml
        STATE_DIR=$USER_STATE
        MANIFEST_DIRS=("$HOME/.mozilla/native-messaging-hosts")
    fi
    RECORD=$STATE_DIR/installed-files
}

USER_CONFIG=${XDG_CONFIG_HOME:-${HOME:-}/.config}
USER_STATE=${XDG_DATA_HOME:-${HOME:-}/.local/share}/$NAME
ENV_FILE=$USER_CONFIG/plasma-workspace/env/$NAME.sh
PROFILE_RECORD=$USER_STATE/profile-changes

# ---------------------------------------------------------------- versions

package_version() {
    sed -n 's/^version=//p' "$SRC/BUILD-INFO"
}

# The version installed with the state directory $1, or nothing. The first
# release did not record it.
installed_version() {
    [[ -f $1/installed-files ]] || return 0
    if [[ -f $1/version ]]; then
        cat -- "$1/version"
    else
        echo 0.9.1
    fi
}

is_older() { # version, than
    [[ $1 != "$2" && $(printf '%s\n%s\n' "$1" "$2" | sort -V | head -n 1) == "$1" ]]
}

SYSTEM_STATE=$SYSROOT/usr/local/share/$NAME

# One line for each installed copy.
installed_summary() {
    local version
    version=$(installed_version "$USER_STATE")
    [[ -n $version ]] && echo "• version $version for you only"
    version=$(installed_version "$SYSTEM_STATE")
    [[ -n $version ]] && echo "• version $version for all users"
    return 0
}

# ---------------------------------------------------------------- copying files
# These run as root for a system-wide installation.

json_string() {
    local text=${1//\\/\\\\}
    printf '"%s"' "${text//\"/\\\"}"
}

# Installs one file and remembers it, so that it can be removed again.
put() { # mode source destination
    mkdir -p -- "$(dirname -- "$3")"
    rm -f -- "$3"
    cp -- "$2" "$3"
    chmod "$1" "$3"
    echo "$3" >>"$RECORD"
}

install_components() {
    umask 022
    remove_components
    mkdir -p -- "$STATE_DIR"
    : >"$RECORD"
    local relative directory
    put 755 "$FILES/$HOST_BINARY" "$HOST_DIR/$HOST_BINARY"
    while IFS= read -r -d '' relative; do
        put 644 "$FILES/plugins/$relative" "$PLUGIN_DIR/$relative"
    done < <(cd -- "$FILES/plugins" && find . -type f -printf '%P\0')
    while IFS= read -r -d '' relative; do
        put 644 "$FILES/qml/$relative" "$QML_DIR/$relative"
    done < <(cd -- "$FILES/qml" && find . -type f -printf '%P\0')
    package_version >"$STATE_DIR/version"
    echo "$STATE_DIR/version" >>"$RECORD"
    # A copy for installing into Thunderbird by hand.
    put 644 "$FILES/$XPI" "$STATE_DIR/$XPI"
    for directory in "${MANIFEST_DIRS[@]}"; do
        mkdir -p -- "$directory"
        rm -f -- "$directory/$HOST_NAME.json"
        cat >"$directory/$HOST_NAME.json" <<EOF
{
  "name": "$HOST_NAME",
  "description": "Exports Thunderbird calendar events to KDE Plasma",
  "path": $(json_string "$HOST_DIR/$HOST_BINARY"),
  "type": "stdio",
  "allowed_extensions": ["$EXTENSION_ID"]
}
EOF
        chmod 644 "$directory/$HOST_NAME.json"
        echo "$directory/$HOST_NAME.json" >>"$RECORD"
    done
}

# Removes what an earlier installation recorded, and the directories that are
# then empty and belonged to this project alone.
remove_components() {
    [[ -f $RECORD ]] || return 0
    local file
    while IFS= read -r file; do
        [[ -n $file ]] && rm -f -- "$file"
    done <"$RECORD"
    rm -f -- "$RECORD"
    local directory
    for directory in "$QML_DIR/org/kde/ThunderbirdCalendarPlugin/src" \
        "$QML_DIR/org/kde/ThunderbirdCalendarPlugin" "$HOST_DIR" "$STATE_DIR"; do
        rmdir -- "$directory" 2>/dev/null || true
    done
}

# ---------------------------------------------------------------- dialogs

dialog() { kdialog --title "$TITLE" "$@"; }
message() { dialog --msgbox "$1"; }
confirm() { dialog --yesno "$1"; }
proceed_anyway() { dialog --warningcontinuecancel "$1"; }
fail() {
    dialog --error "$1"
    exit 1
}
cancelled() { exit 0; }

# ---------------------------------------------------------------- checks

# Whether a command prints a line that matches. The output is collected first:
# with pipefail, "command | grep -q" can report failure although grep matched.
prints() { # grep-options pattern command...
    local options=$1 pattern=$2 output
    shift 2
    output=$("$@" 2>/dev/null) || return 1
    grep -q "$options" -- "$pattern" <<<"$output"
}

qt_version() { # of the Qt library that a binary loads
    local library
    library=$(ldd "$1" 2>/dev/null | sed -n 's/.*libQt6Core[^=]*=> \(.*\) (0x[0-9a-f]*)$/\1/p')
    [[ -n $library ]] || return 1
    library=$(readlink -f -- "$library")
    echo "${library##*.so.}"
}

# Stops with an explanation if the prebuilt binaries cannot run here.
check_system() {
    local arch built here problems binary
    if [[ -e $SYSROOT/etc/NIXOS ]] || grep -qs '^ID=nixos' "$SYSROOT/etc/os-release"; then
        fail "These prebuilt binaries cannot run on NixOS. Use the project's Nix flake instead; see the README."
    fi
    arch=$(sed -n 's/^arch=//p' "$SRC/BUILD-INFO")
    if [[ -n $arch && $(uname -m) != "$arch" ]]; then
        fail "This archive is for $arch computers, and this one is $(uname -m). Build from source instead."
    fi
    problems=$(
        for binary in "$FILES/$HOST_BINARY" "$FILES"/plugins/plasmacalendarplugins/*.so \
            "$FILES"/qml/org/kde/ThunderbirdCalendarPlugin/*.so; do
            ldd "$binary" 2>&1 || true
        done | grep 'not found' | sed 's/^[[:space:]]*//' | sort -u || true
    )
    if [[ -n $problems ]]; then
        fail "Some libraries that the components need are missing or too old:

$(head -n 8 <<<"$problems")

Install Qt 6 and KDE Frameworks 6 (KConfig, KCoreAddons, KDeclarative), or build from source."
    fi
    # A program can have every library it needs and still be refused by the
    # loader, so try the host. Without input it starts and exits at once; the
    # temporary directory keeps it away from a host that Thunderbird runs.
    local trial status=0 output
    trial=$(mktemp -d)
    output=$(XDG_RUNTIME_DIR=$trial XDG_CACHE_HOME=$trial "$FILES/$HOST_BINARY" </dev/null 2>&1) || status=$?
    rm -rf -- "$trial"
    if ((status != 0)); then
        fail "The native host does not run on this system (exit status $status):

$(tail -n 4 <<<"$output")

Build from source instead; see the README."
    fi
    # Qt refuses to load a plugin that was built with a newer minor version.
    built=$(sed -n 's/^qt=//p' "$SRC/BUILD-INFO")
    here=$(qt_version "$FILES/$HOST_BINARY") || return 0
    if [[ -n $built ]] && [[ $(printf '%s\n' "${built%.*}" "${here%.*}" | sort -V | head -n 1) != "${built%.*}" ]]; then
        fail "These components need Qt ${built%.*} or newer, and this system has Qt $here. Build from source instead."
    fi
}

proxy_available() {
    # Both lists include services that D-Bus would start on demand.
    if command -v busctl >/dev/null \
        && prints -E "^$PROXY_NAME([[:space:]]|\$)" busctl --user list --no-legend; then
        return 0
    fi
    if command -v dbus-send >/dev/null \
        && prints -F "\"$PROXY_NAME\"" dbus-send --session --print-reply --dest=org.freedesktop.DBus \
            /org/freedesktop/DBus org.freedesktop.DBus.ListActivatableNames; then
        return 0
    fi
    local directory
    for directory in "$SYSROOT/usr/share" "$SYSROOT/usr/local/share" "${XDG_DATA_HOME:-$HOME/.local/share}"; do
        [[ -f $directory/dbus-1/services/$PROXY_NAME.service ]] && return 0
    done
    return 1
}

warn_no_proxy() {
    proceed_anyway "xdg-native-messaging-proxy is not installed.

Flatpak Thunderbird will not work with this extension without it. Install it with your distribution's package manager, or from https://github.com/flatpak/xdg-native-messaging-proxy, then start Thunderbird again.

Continue the installation?" || cancelled
}

thunderbird_running() {
    if command -v pgrep >/dev/null \
        && pgrep -u "$(id -u)" -x 'thunderbird|thunderbird-bin|\.thunderbird-wr.*' >/dev/null; then
        return 0
    fi
    command -v flatpak >/dev/null && prints -ix 'org\.mozilla\.thunderbird' flatpak ps --columns=application
}

wait_for_thunderbird_to_close() {
    while thunderbird_running; do
        proceed_anyway "Thunderbird is running. Quit it, then press Continue.

It only notices an add-on copied into a profile when it starts." || cancelled
    done
}

# ---------------------------------------------------------------- profiles

# The Flatpak application that owns a profile directory, or nothing.
flatpak_id_of() {
    local id
    for id in "${FLATPAK_IDS[@]}"; do
        if [[ $1/ == */.var/app/$id/* ]]; then
            echo "$id"
            return 0
        fi
    done
}

# Prints "directory<TAB>name" for each profile listed below a Thunderbird root,
# the ones that Thunderbird actually uses first.
profiles_in() {
    local root=$1 used=
    [[ -f $root/profiles.ini ]] || return 0
    if [[ -f $root/installs.ini ]]; then
        used=$(sed -n 's/^Default=//p' "$root/installs.ini" | tr -d '\r')
    fi
    awk -v root="$root" -v used="$used" '
        function emit(   directory, line) {
            if (path == "") return
            directory = relative == "0" ? path : root "/" path
            line = directory "\t" name
            if (used == "" ? standard == "1" : (path in in_use)) print line "\tin use"
            else others[++count] = line "\t"
        }
        BEGIN { n = split(used, list, "\n"); for (i = 1; i <= n; i++) in_use[list[i]] = 1 }
        { sub(/\r$/, "") }
        /^\[/ { emit(); profile = /^\[Profile/; path = ""; name = ""; relative = "1"; standard = "0"; next }
        profile && /^Path=/ { path = substr($0, 6) }
        profile && /^Name=/ { name = substr($0, 6) }
        profile && /^IsRelative=/ { relative = substr($0, 12) }
        profile && /^Default=/ { standard = substr($0, 9) }
        END { emit(); for (i = 1; i <= count; i++) print others[i] }
    ' "$root/profiles.ini"
}

# Fills PROFILE_DIRS and PROFILE_LABELS from the standard places.
find_profiles() {
    PROFILE_DIRS=()
    PROFILE_LABELS=()
    local roots=("$USER_CONFIG/thunderbird" "$HOME/.thunderbird") kinds=(Thunderbird Thunderbird)
    local id
    for id in "${FLATPAK_IDS[@]}"; do
        roots+=("$HOME/.var/app/$id/config/thunderbird" "$HOME/.var/app/$id/.thunderbird")
        kinds+=("Flatpak Thunderbird" "Flatpak Thunderbird")
    done
    local index directory name state
    for index in "${!roots[@]}"; do
        while IFS=$'\t' read -r directory name state; do
            [[ -d $directory ]] || continue
            PROFILE_DIRS+=("$directory")
            PROFILE_LABELS+=("${kinds[index]}: ${name:-$(basename -- "$directory")}${state:+ ($state)}")
        done < <(profiles_in "${roots[index]}")
    done
}

# Sets PROFILE to the chosen profile directory, or to nothing.
choose_profile() {
    local choices=() index selected=manual choice
    find_profiles
    for index in "${!PROFILE_DIRS[@]}"; do
        if [[ $selected == manual && ${PROFILE_LABELS[index]} == *"(in use)" ]]; then
            selected=$index
        fi
    done
    [[ $selected == manual && ${#PROFILE_DIRS[@]} -gt 0 ]] && selected=0
    for index in "${!PROFILE_DIRS[@]}"; do
        choices+=("$index" "${PROFILE_LABELS[index]}" "$([[ $index == "$selected" ]] && echo on || echo off)")
    done
    choices+=(manual "Choose a profile folder myself…" "$([[ $selected == manual ]] && echo on || echo off)")
    choices+=(none "Skip: I will add the extension from Thunderbird" off)
    choice=$(dialog --radiolist "Which Thunderbird profile should get the extension?
Only one profile can use it at a time." "${choices[@]}") || cancelled

    case $choice in
    none) PROFILE= ;;
    manual)
        while true; do
            PROFILE=$(dialog --getexistingdirectory "$HOME") || cancelled
            [[ -f $PROFILE/prefs.js || -f $PROFILE/times.json ]] && break
            proceed_anyway "That folder is not a Thunderbird profile: it has no prefs.js.

In Thunderbird, Help → Troubleshooting Information → Profile Folder → Open Folder shows the right one." || cancelled
        done
        ;;
    *) PROFILE=${PROFILE_DIRS[choice]} ;;
    esac
}

# Profiles other than $PROFILE that have the extension, one per line.
other_profiles_with_extension() {
    {
        if ((${#PROFILE_DIRS[@]})); then
            printf '%s\n' "${PROFILE_DIRS[@]}"
        fi
        if [[ -f $PROFILE_RECORD ]]; then
            sed -n "s|^xpi\t\(.*\)/extensions/[^/]*$|\1|p" "$PROFILE_RECORD"
        fi
    } | sort -u | while IFS= read -r directory; do
        if [[ -f $directory/extensions/$EXTENSION_ID.xpi && ! $directory -ef $PROFILE ]]; then
            echo "$directory"
        fi
    done
}

has_flatpak_thunderbird() {
    local id
    for id in "${FLATPAK_IDS[@]}"; do
        [[ -d $HOME/.var/app/$id ]] && return 0
    done
    return 1
}

# ---------------------------------------------------------------- installing

install_extension() {
    mkdir -p -- "$PROFILE/extensions" "$USER_STATE"
    rm -f -- "$PROFILE/extensions/$EXTENSION_ID.xpi"
    cp -- "$FILES/$XPI" "$PROFILE/extensions/$EXTENSION_ID.xpi"
    record_profile_change xpi "$PROFILE/extensions/$EXTENSION_ID.xpi"
}

record_profile_change() {
    mkdir -p -- "$USER_STATE"
    local line="$1"$'\t'"$2"
    grep -Fxqs -- "$line" "$PROFILE_RECORD" || echo "$line" >>"$PROFILE_RECORD"
}

forget_profile_change() { # kind, value
    [[ -f $PROFILE_RECORD ]] || return 0
    local kept
    kept=$(grep -Fxv -- "$1"$'\t'"$2" "$PROFILE_RECORD" || true)
    if [[ -n $kept ]]; then
        printf '%s\n' "$kept" >"$PROFILE_RECORD"
    else
        rm -f -- "$PROFILE_RECORD"
    fi
}

# Takes the extension, and what was set up for it, out of a profile.
remove_from_profile() { # profile directory, application ID of the new profile
    rm -f -- "$1/extensions/$EXTENSION_ID.xpi"
    forget_profile_change xpi "$1/extensions/$EXTENSION_ID.xpi"
    if grep -Fxqs -- "userjs"$'\t'"$1/user.js" "$PROFILE_RECORD"; then
        remove_preference "$1/user.js"
        forget_profile_change userjs "$1/user.js"
    fi
    # The Flatpak permission is shared by all profiles of an application.
    local id
    id=$(flatpak_id_of "$1")
    if [[ -n $id && $id != "$2" ]] && grep -Fxqs -- "override"$'\t'"$id" "$PROFILE_RECORD"; then
        withdraw_permission "$id"
        forget_profile_change override "$id"
    fi
}

withdraw_permission() { # application ID
    command -v flatpak >/dev/null && flatpak override --user "--no-talk-name=$PROXY_NAME" "$1" || true
}

# Lets Flatpak Thunderbird reach the proxy. $1 is its application ID.
set_up_flatpak() {
    if ! confirm "Flatpak Thunderbird needs two changes to reach the native host through xdg-native-messaging-proxy:

• permission to talk to the proxy (flatpak override), and
• the setting $PROXY_PREF = 2 in this profile (added to user.js).

This weakens the Flatpak sandbox. Make these changes?"; then
        NOTES+="
Flatpak setup was skipped; the README explains how to do it by hand."
        return 0
    fi
    if command -v flatpak >/dev/null && flatpak override --user "--talk-name=$PROXY_NAME" "$1"; then
        record_profile_change override "$1"
    else
        NOTES+="
The Flatpak permission could not be set. Run: flatpak override --user --talk-name=$PROXY_NAME $1"
    fi
    remove_preference "$PROFILE/user.js"
    printf '%s\nuser_pref("%s", 2); %s\n' "$PREF_MARK" "$PROXY_PREF" "$PREF_MARK" >>"$PROFILE/user.js"
    record_profile_change userjs "$PROFILE/user.js"
}

remove_preference() { # user.js
    [[ -f $1 ]] || return 0
    local kept
    kept=$(grep -Fv -- "$PREF_MARK" "$1" || true)
    if [[ -n $kept ]]; then
        printf '%s\n' "$kept" >"$1"
    else
        rm -f -- "$1"
    fi
}

# Plasma does not look in the home directory for plugins by default.
write_environment_file() {
    mkdir -p -- "$(dirname -- "$ENV_FILE")"
    cat >"$ENV_FILE" <<'EOF'
# Added by the thunderbird-plasma-calendar installer: lets Plasma find the
# plugin installed for this user.
export QT_PLUGIN_PATH="$HOME/.local/lib/qt6/plugins${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
export QML_IMPORT_PATH="$HOME/.local/lib/qt6/qml${QML_IMPORT_PATH:+:$QML_IMPORT_PATH}"
EOF
}

as_root() { # action
    command -v pkexec >/dev/null || fail "pkexec (polkit) is needed to install for all users."
    pkexec "$BASH" "$SELF" "$1"
}

restart_plasma() {
    if confirm "Restart Plasma now to load the plugin?"; then
        systemctl --user restart plasma-plasmashell.service \
            || message "Plasma could not be restarted. Log out and back in instead."
    fi
}

install_flow() {
    local scope profile_text flatpak_id="" version
    check_system
    version=$(package_version)
    scope=$(dialog --radiolist "Install version $version of the Plasma plugin and the native host for:" \
        user "Me only (in my home folder)" on \
        system "All users (needs an administrator password)" off) || cancelled
    if ! set_scope "$scope"; then
        fail "The system's Qt 6 plugin folder could not be found. Install for yourself only, or build from source."
    fi
    if [[ $SCOPE == system && -e $SYSROOT/run/ostree-booted ]]; then
        fail "/usr is read-only on this system. Install for yourself only."
    fi

    local own=$USER_STATE other=$SYSTEM_STATE own_version other_version
    if [[ $SCOPE == system ]]; then
        own=$SYSTEM_STATE other=$USER_STATE
    fi
    own_version=$(installed_version "$own")
    other_version=$(installed_version "$other")
    local newest=$own_version
    if [[ -n $other_version ]] && { [[ -z $newest ]] || is_older "$newest" "$other_version"; }; then
        newest=$other_version
    fi
    if [[ -n $newest ]] && is_older "$version" "$newest"; then
        proceed_anyway "Version $newest is installed, and this archive holds the older version $version.

Install the older version anyway?" || cancelled
    fi

    # A copy in the other place would compete with the new one.
    local remove_other="" other_line=""
    if [[ -n $other_version ]]; then
        local question
        if [[ $SCOPE == system ]]; then
            question="Version $other_version is also installed for you only, and that copy takes priority over one for all users. If you keep it, you go on using it.

Remove your own copy?"
        else
            question="Version $other_version is also installed for all users. Yours takes priority for you; other users go on using that one.

Remove the copy for all users? This needs an administrator password."
        fi
        if confirm "$question"; then
            remove_other=yes
            other_line="Removes the other copy (version $other_version)."
        else
            other_line="Keeps the other copy (version $other_version)."
        fi
    fi

    choose_profile
    local others=() old_profile_line=
    if [[ -n $PROFILE ]]; then
        flatpak_id=$(flatpak_id_of "$PROFILE")
        profile_text=$PROFILE
        mapfile -t others < <(other_profiles_with_extension)
        if ((${#others[@]})); then
            if confirm "The extension is also in:

$(printf '• %s\n' "${others[@]}")

Only one profile can use it at a time. Remove it from there?"; then
                old_profile_line="Removes the extension from $(printf '%s ' "${others[@]}")"
            else
                others=()
            fi
        fi
    else
        profile_text="not installed by this program"
    fi
    if { [[ -n $flatpak_id ]] || { [[ -z $PROFILE ]] && has_flatpak_thunderbird; }; } && ! proxy_available; then
        warn_no_proxy
    fi
    local change="new installation"
    if [[ -n $own_version ]]; then
        if [[ $own_version == "$version" ]]; then
            change="reinstalls the same version"
        elif is_older "$own_version" "$version"; then
            change="updates $own_version"
        else
            change="replaces the newer $own_version"
        fi
    fi
    confirm "Ready to install.

Version: $version ($change)
Plugin and native host: $([[ $SCOPE == user ]] && echo "for you only" || echo "for all users")
Extension: $profile_text
${other_line:+$'\n'$other_line}${old_profile_line:+$'\n'$old_profile_line}

Continue?" || cancelled
    if [[ -n $PROFILE ]]; then wait_for_thunderbird_to_close; fi

    NOTES=
    if [[ $SCOPE == system ]]; then
        as_root --system-install || fail "The system-wide installation did not complete."
        if [[ -n $remove_other ]]; then
            (set_scope user && remove_components)
            rm -f -- "$ENV_FILE"
        fi
        # A manifest of your own would take precedence over the system one,
        # which is only wanted if you are keeping your own copy.
        if [[ -n $remove_other || -z $other_version ]]; then
            rm -f -- "$HOME/.mozilla/native-messaging-hosts/$HOST_NAME.json"
        fi
    else
        install_components
        write_environment_file
        if [[ -n $remove_other ]] && ! as_root --system-uninstall; then
            NOTES+="
The copy for all users could not be removed."
        fi
    fi
    if [[ -n $PROFILE ]]; then
        install_extension
        local old
        for old in "${others[@]}"; do
            remove_from_profile "$old" "$flatpak_id"
        done
        if [[ -n $flatpak_id ]]; then set_up_flatpak "$flatpak_id"; fi
    else
        NOTES+="
To add the extension: in Thunderbird open Add-ons and Themes, choose Install Add-on From File in the gear menu, and select $STATE_DIR/$XPI"
    fi

    local next="Start Thunderbird, then enable Thunderbird Calendar under Configure Digital Clock → Calendar Events."
    if [[ $SCOPE == user && :${QT_PLUGIN_PATH:-}: != *:"$PLUGIN_DIR":* ]]; then
        message "Version $version is installed.

Log out and back in, so that Plasma finds the plugin. $next$NOTES"
    else
        message "Version $version is installed.

$next$NOTES"
        restart_plasma
    fi
}

# ---------------------------------------------------------------- uninstalling

is_installed() {
    [[ -f $USER_STATE/installed-files || -f $SYSROOT/usr/local/share/$NAME/installed-files || -f $PROFILE_RECORD ]]
}

uninstall_flow() {
    confirm "Remove Thunderbird Calendar for Plasma?" || cancelled
    wait_for_thunderbird_to_close
    if [[ -f $SYSROOT/usr/local/share/$NAME/installed-files ]]; then
        as_root --system-uninstall || fail "The system-wide files could not be removed."
    fi
    if [[ -f $PROFILE_RECORD ]]; then
        local kind value
        while IFS=$'\t' read -r kind value; do
            case $kind in
            xpi) rm -f -- "$value" ;;
            userjs) remove_preference "$value" ;;
            override) withdraw_permission "$value" ;;
            esac
        done <"$PROFILE_RECORD"
        rm -f -- "$PROFILE_RECORD"
    fi
    if [[ -f $USER_STATE/installed-files ]]; then
        set_scope user
        remove_components
        rm -f -- "$ENV_FILE"
    fi
    rmdir -- "$USER_STATE" 2>/dev/null || true
    local cache=${XDG_CACHE_HOME:-$HOME/.cache}/plasma-thunderbird-calendar
    if [[ -d $cache ]] && confirm "Also delete the exported calendar data in $cache?"; then
        rm -rf -- "$cache"
    fi
    message "Removed. Log out and back in to unload the plugin."
}

# ---------------------------------------------------------------- start

case ${1:-} in
--system-install | --system-uninstall)
    [[ -n $SYSROOT ]] || export PATH=/usr/sbin:/usr/bin:/sbin:/bin
    set_scope system
    if [[ $1 == --system-install ]]; then install_components; else remove_components; fi
    exit 0
    ;;
"") ;;
*)
    echo "Usage: $0    (opens the graphical installer)" >&2
    exit 2
    ;;
esac

if ! command -v kdialog >/dev/null; then
    echo "$TITLE needs kdialog. Install your distribution's kdialog package and run this again." >&2
    # Nobody sees that when the script was started from the file manager.
    command -v notify-send >/dev/null && notify-send "$TITLE" "Install kdialog, then run the installer again." || true
    exit 1
fi
if [[ $(id -u) == 0 && -z $SYSROOT ]]; then
    fail "Run the installer as your normal user. It asks for a password itself when it needs one."
fi
[[ -d $FILES ]] || fail "The files folder is missing. Extract the whole archive and run install.sh from it."

if is_installed; then
    action=$(dialog --menu "Thunderbird Calendar is installed:

$(installed_summary)

This archive holds version $(package_version)." \
        install "Install version $(package_version)" uninstall "Uninstall") || cancelled
else
    action=install
fi
if [[ $action == uninstall ]]; then
    uninstall_flow
else
    install_flow
fi
