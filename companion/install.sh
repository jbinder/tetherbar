#!/usr/bin/env bash
# Installs tetherctl.apk into the phone's *current* Android user, grants the
# permission the Tethering service checks, unlocks hidden-API reflection, and
# runs a dry request so failures show up here rather than in the tray.
set -euo pipefail
cd "$(dirname "$0")"
PKG=dev.devj.tetherctl

[ -f tetherctl.apk ] || ./build.sh
adb get-state >/dev/null 2>&1 || { echo "no phone attached (adb devices)"; exit 2; }

USER_ID="$(adb shell am get-current-user | tr -d '\r')"
echo "installing for Android user $USER_ID"
adb install -r --user "$USER_ID" tetherctl.apk

# What TetheringService accepts from a non-system caller.
adb shell appops set --user "$USER_ID" $PKG WRITE_SETTINGS allow
# TetheringManager is @SystemApi; let the app reflect on it.
adb shell settings put global hidden_api_policy 1

echo
echo "dry run (asks for USB tethering state, then reads back):"
adb shell am broadcast --user current --include-stopped-packages \
    -n $PKG/.TetherReceiver -a $PKG.SET --es channel usb --es state off | grep -E "result=|Error"
echo
echo "done. The tray uses this app automatically from now on."
