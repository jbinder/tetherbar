#!/usr/bin/env bash
# Builds companion/tetherctl.apk with the bare SDK tools — no Gradle.
set -euo pipefail
cd "$(dirname "$0")"

SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-/opt/android-sdk}}"
BT="$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)"
PLATFORM="$(ls -d "$SDK"/platforms/android-* | sort -V | tail -1)/android.jar"
KEYSTORE="${TETHERCTL_KEYSTORE:-$HOME/.local/share/hotspot-switcher/tetherctl.jks}"
KEYPASS="${TETHERCTL_KEYPASS:-tetherctl-local}"

echo "build-tools: $BT"
echo "platform:    $PLATFORM"

rm -rf build && mkdir -p build/classes build/dex

# 1. manifest -> resource-less base apk
"$BT/aapt2" link -o build/base.apk -I "$PLATFORM" --manifest AndroidManifest.xml

# 2. java -> class files
javac --release 11 -Xlint:-options -classpath "$PLATFORM" -d build/classes \
    $(find src -name '*.java')

# 3. class files -> classes.dex
"$BT/d8" --release --min-api 30 --lib "$PLATFORM" --output build/dex \
    $(find build/classes -name '*.class')

# 4. dex into the apk
python3 - <<'PY'
import zipfile, shutil
shutil.copy("build/base.apk", "build/unsigned.apk")
with zipfile.ZipFile("build/unsigned.apk", "a", zipfile.ZIP_DEFLATED) as z:
    z.write("build/dex/classes.dex", "classes.dex")
PY

# 5. align + sign. The key only proves later updates come from the same
#    machine; it is a local personal key, not a distribution key.
if [ ! -f "$KEYSTORE" ]; then
    mkdir -p "$(dirname "$KEYSTORE")"
    keytool -genkeypair -keystore "$KEYSTORE" -storepass "$KEYPASS" -keypass "$KEYPASS" \
        -alias tetherctl -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=hotspot-switcher tetherctl" >/dev/null
    echo "created signing key $KEYSTORE"
fi
"$BT/zipalign" -f -p 4 build/unsigned.apk build/aligned.apk
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass "pass:$KEYPASS" --ks-key-alias tetherctl \
    --out tetherctl.apk build/aligned.apk
"$BT/apksigner" verify tetherctl.apk
ls -l tetherctl.apk
