#!/usr/bin/env bash
set -euo pipefail

MODULE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$MODULE")"
SDK="${ANDROID_SDK_ROOT:-$ROOT/tools/android-sdk}"
ANDROID_JAR="$SDK/platforms/${ANDROID_PLATFORM:-android-35}/android.jar"
TOOLS="${ANDROID_BUILD_TOOLS:-}"
if [[ -z "$TOOLS" && -d "$SDK/build-tools" ]]; then
  TOOLS="$(find "$SDK/build-tools" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -n 1)"
fi
if [[ -z "${JAVA_HOME:-}" && -d "$ROOT/tools/jdk" ]]; then export JAVA_HOME="$ROOT/tools/jdk"; fi
if [[ -n "${JAVA_HOME:-}" ]]; then export PATH="$JAVA_HOME/bin:$PATH"; fi
WORK="$MODULE/build"
KEYSTORE="$ROOT/dist/debug.keystore"
APK="$ROOT/dist/lanmirror-tv.apk"
for file in "$ANDROID_JAR" "$KEYSTORE"; do
  [[ -f "$file" ]] || { echo "Missing $file (build the phone APK first for the shared key)" >&2; exit 2; }
done
for tool in java javac jar zip "$TOOLS"/{aapt2,d8,zipalign,apksigner}; do
  command -v "$tool" >/dev/null || { echo "Missing tool: $tool" >&2; exit 2; }
done

rm -rf "$WORK"
mkdir -p "$WORK"/{generated,classes,dex}
"$TOOLS/aapt2" compile --dir "$MODULE/res" -o "$WORK/resources.zip"
"$TOOLS/aapt2" link -I "$ANDROID_JAR" --manifest "$MODULE/AndroidManifest.xml" \
  --java "$WORK/generated" -o "$WORK/unsigned.apk" "$WORK/resources.zip"
mapfile -t SOURCES < <(find "$MODULE/src" "$WORK/generated" -name '*.java' | sort)
javac --release 17 -encoding UTF-8 -classpath "$ANDROID_JAR" -d "$WORK/classes" "${SOURCES[@]}"
jar cf "$WORK/classes.jar" -C "$WORK/classes" .
"$TOOLS/d8" --min-api 29 --lib "$ANDROID_JAR" --output "$WORK/dex" "$WORK/classes.jar"
(cd "$WORK/dex" && zip -q "$WORK/unsigned.apk" classes.dex)
"$TOOLS/zipalign" -f 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"
"$TOOLS/apksigner" sign --ks "$KEYSTORE" --ks-key-alias androiddebugkey --ks-pass pass:android \
  --key-pass pass:android --v4-signing-enabled false --out "$APK" "$WORK/aligned.apk"
"$TOOLS/apksigner" verify --verbose --print-certs "$APK"
echo "APK: $APK ($(stat -c %s "$APK") bytes)"
