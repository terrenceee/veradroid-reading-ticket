#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SDK="${ANDROID_SDK_DIR:-/tmp/android-sdk}"
JAVA_HOME_DIR="${JAVA_HOME:-/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home}"
export PATH="$JAVA_HOME_DIR/bin:$PATH"

ANDROID_JAR=$(ls "$SDK"/android-*/android.jar | head -n 1)
BT_DIR=$(dirname "$(ls "$SDK"/*/aapt2 | head -n 1)")

BUILD="$SCRIPT_DIR/build"
rm -rf "$BUILD"
mkdir -p "$BUILD/gen" "$BUILD/obj" "$BUILD/dex"

"$BT_DIR/aapt2" link \
  -o "$BUILD/unaligned.apk" \
  -I "$ANDROID_JAR" \
  --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
  --java "$BUILD/gen" \
  --min-sdk-version 21 \
  --target-sdk-version 22

javac --release 8 -classpath "$ANDROID_JAR" -d "$BUILD/obj" \
  "$SCRIPT_DIR/src/com/veradroid/ticketsettings/MainActivity.java"

(cd "$BUILD/obj" && jar cf "$BUILD/classes.jar" .)

"$BT_DIR/d8" --min-api 21 --lib "$ANDROID_JAR" --output "$BUILD/dex" "$BUILD/classes.jar"

(cd "$BUILD/dex" && zip -q -u "$BUILD/unaligned.apk" classes.dex)

"$BT_DIR/zipalign" -f 4 "$BUILD/unaligned.apk" "$BUILD/aligned.apk"

KEYSTORE="$SCRIPT_DIR/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  keytool -genkeypair -v -keystore "$KEYSTORE" -storepass android -keypass android \
    -alias ticketsettings -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=TicketSettings,OU=VeraDroid,O=Local,L=Local,ST=Local,C=CN" >/dev/null 2>&1
fi

OUT_APK="$SCRIPT_DIR/TicketSettings.apk"
"$BT_DIR/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
  --v1-signing-enabled true --v2-signing-enabled true \
  --out "$OUT_APK" "$BUILD/aligned.apk"

"$BT_DIR/apksigner" verify "$OUT_APK"
ls -lh "$OUT_APK"
