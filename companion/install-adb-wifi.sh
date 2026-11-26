#!/usr/bin/env bash
# Opt-in: keep Android 11+'s "Wireless debugging" on across Wi-Fi changes and
# reboots, so adb can reach the phone without USB on networks where you have
# ticked "Always allow on this network".
#
# Installs Tether Control into an Android user (default 0, the owner/admin:
# always running, including right after boot before anyone logs in), grants it
# WRITE_SECURE_SETTINGS, puts it on the battery-optimisation allowlist (its
# jobs never run otherwise: an app nobody opens sits in the NEVER standby
# bucket), and switches the feature on. `off` undoes the allowlist entry.
#
#   install-adb-wifi.sh [--user N] [on|off|status]
#
# User 0 may belong to someone else on a shared phone: ask them first.
set -euo pipefail
cd "$(dirname "$0")"
PKG=dev.devj.tetherctl
USER_ID=0
STATE=on

while [ $# -gt 0 ]; do
    case "$1" in
        --user) USER_ID="$2"; shift 2 ;;
        on|off|status) STATE="$1"; shift ;;
        *) echo "usage: $0 [--user N] [on|off|status]" >&2; exit 2 ;;
    esac
done

# A Wi-Fi adb connection to a phone that has left the network stays listed as
# "device" until TCP gives up (~15 min), and every command to it hangs.
timeout 10 adb shell true >/dev/null 2>&1 \
    || { echo "no phone reachable (adb devices; adb disconnect stale ip:port entries)"; exit 2; }

control() {
    timeout 20 adb shell am broadcast --user "$USER_ID" --include-stopped-packages \
        -n $PKG/.AdbWifiControl -a $PKG.ADB_WIFI --es state "$1" | grep -E "result=|Error"
}

if [ "$STATE" = on ]; then
    [ -f tetherctl.apk ] || ./build.sh
    echo "installing for Android user $USER_ID"
    adb install -r --user "$USER_ID" tetherctl.apk
    adb shell pm grant --user "$USER_ID" $PKG android.permission.WRITE_SECURE_SETTINGS
    adb shell dumpsys deviceidle whitelist +$PKG >/dev/null
fi
control "$STATE"
if [ "$STATE" = off ]; then
    adb shell dumpsys deviceidle whitelist -$PKG >/dev/null
fi
if [ "$STATE" = status ]; then
    echo "standby bucket (user $USER_ID): $(adb shell am get-standby-bucket --user "$USER_ID" $PKG | tr -d '\r')  (5 = exempted; 40+ = jobs rarely/never run)"
fi
