#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
if [[ -n "${JAVA_HOME:-}" ]]; then export PATH="$JAVA_HOME/bin:$PATH"; fi
SDK_ROOT="${ANDROID_SDK_ROOT:-$REPO_DIR/tools/android-sdk}"
JAVA_BIN="${JAVA_HOME:+$JAVA_HOME/bin/}java"
JAVAC_BIN="${JAVA_HOME:+$JAVA_HOME/bin/}javac"
if ! command -v "$JAVA_BIN" >/dev/null 2>&1; then JAVA_BIN=java; fi
if ! command -v "$JAVAC_BIN" >/dev/null 2>&1; then JAVAC_BIN=javac; fi
if [[ ! -d "$SDK_ROOT" ]]; then SDK_ROOT="$HOME/workspace/lan-mirror/tools/android-sdk"; fi
PLATFORM="${ANDROID_PLATFORM:-android-35}"
ANDROID_JAR="$SDK_ROOT/platforms/$PLATFORM/android.jar"
BUILD_TOOLS="${ANDROID_BUILD_TOOLS:-}"
if [[ -z "$BUILD_TOOLS" ]]; then
  BUILD_TOOLS="$(find "$SDK_ROOT/build-tools" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort -V | tail -n 1)"
fi
if [[ -z "$BUILD_TOOLS" || ! -f "$ANDROID_JAR" ]]; then
  echo "Android SDK tools missing. Expected $ANDROID_JAR and build-tools under $SDK_ROOT" >&2
  exit 2
fi
AAPT2="$BUILD_TOOLS/aapt2"; D8="$BUILD_TOOLS/d8"; ZIPALIGN="$BUILD_TOOLS/zipalign"; APKSIGNER="$BUILD_TOOLS/apksigner"
for tool in "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER"; do [[ -x "$tool" ]] || { echo "Missing executable: $tool" >&2; exit 2; }; done
[[ -x "$JAVAC_BIN" ]] || { echo "javac not found (set JAVA_HOME)" >&2; exit 2; }
JAR_BIN="${JAVA_HOME:+$JAVA_HOME/bin/}jar"
KEYTOOL_BIN="${JAVA_HOME:+$JAVA_HOME/bin/}keytool"
command -v "$JAR_BIN" >/dev/null 2>&1 || JAR_BIN=jar
command -v "$KEYTOOL_BIN" >/dev/null 2>&1 || KEYTOOL_BIN=keytool

WORK="$SCRIPT_DIR/build"
DIST="$REPO_DIR/dist"
rm -rf "$WORK"
mkdir -p "$WORK/compiled" "$WORK/generated" "$WORK/classes" "$WORK/dex" "$DIST"
echo "[1/7] aapt2 compile resources"
mapfile -t RES_FILES < <(find "$SCRIPT_DIR/res" -type f \( -name '*.xml' -o -name '*.png' -o -name '*.webp' \) | sort)
if ((${#RES_FILES[@]})); then "$AAPT2" compile --dir "$SCRIPT_DIR/res" -o "$WORK/resources.zip"; fi
echo "[2/7] aapt2 link manifest and resources"
LINK_ARGS=(link -I "$ANDROID_JAR" --manifest "$SCRIPT_DIR/AndroidManifest.xml" --java "$WORK/generated" -o "$WORK/unsigned.apk" --min-sdk-version 29 --target-sdk-version 35)
if [[ -f "$WORK/resources.zip" ]]; then LINK_ARGS+=("$WORK/resources.zip"); fi
"$AAPT2" "${LINK_ARGS[@]}"
echo "[3/7] javac source and generated R.java"
mapfile -t JAVA_FILES < <(find "$SCRIPT_DIR/src" "$WORK/generated" -type f -name '*.java' | sort)
"$JAVAC_BIN" --release 8 -classpath "$ANDROID_JAR" -d "$WORK/classes" "${JAVA_FILES[@]}"
echo "[4/7] d8 dex conversion"
"$JAR_BIN" cf "$WORK/classes.jar" -C "$WORK/classes" .
"$D8" --lib "$ANDROID_JAR" --output "$WORK/dex" "$WORK/classes.jar"
echo "[5/7] add classes.dex to APK"
cp "$WORK/unsigned.apk" "$WORK/with-dex.apk"
(cd "$WORK/dex" && zip -q -u "$WORK/with-dex.apk" classes.dex)
echo "[6/7] zipalign"
"$ZIPALIGN" -f 4 "$WORK/with-dex.apk" "$WORK/aligned.apk"
KEYSTORE="$DIST/debug.keystore"
if [[ ! -f "$KEYSTORE" ]]; then
  echo "Creating debug keystore"
  "$KEYTOOL_BIN" -genkeypair -keystore "$KEYSTORE" -storepass android -keypass android -alias androiddebugkey -dname "CN=Android Debug,O=Android,C=US" -keyalg RSA -keysize 2048 -validity 10000
fi
echo "[7/7] apksigner"
"$APKSIGNER" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android --out "$DIST/lanmirror.apk" "$WORK/aligned.apk"
echo "APK: $DIST/lanmirror.apk"
