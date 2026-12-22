#!/usr/bin/env bash
# Compiles the APK (start screen in Java + NativeActivity with libnier.so and libnnsdk.so) into build/mhs3port.apk.
# Needs: Android SDK with NDK 28.2.13676358, build-tools 35.0.0 and platform android-33; a JDK (11+); cmake; python3;
# zip. Run tools/setup.sh once first (third-party sources).
#
# Signing: by default the Android debug keystore (~/.android/debug.keystore, created if missing). For your own release
# key: KEYSTORE=<file> KS_PASS=<password> [KEY_ALIAS=<alias>] tools/build_apk.sh
# RELEASE=1: the build for players (the workflows): -O3 without debug info, unused code and duplicate functions dropped,
# symbols stripped, and an APK that isn't debuggable (ART runs a debuggable app's Java slower). Without it,
# RelWithDebInfo and a debuggable APK, for testing.
# PACKAGE=<name>: the same app under another package name (with LABEL=<name on the home screen>). Some phones give a
# benchmark's package the most CPU and GPU clock (com.antutu.ABenchMark, com.ludashi.benchmark), so the builds have
# those too. Each one installs next to the others with its own settings.
# APK_OUT=<file>: where the APK goes (build/mhs3port.apk by default). VERSION=1.2.3: the app's version.
# Faster rebuilds: ccache is used when it's installed (CCACHE=0 turns it off), and Ninja when it's installed (for a new
# build folder; an old one keeps the generator it was made with). In Termux: pkg install ccache ninja.
# Compila la APK. Firma con la clave de depuración de Android salvo que se pase KEYSTORE.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}"
NDK="${NDK_DIR:-$SDK/ndk/28.2.13676358}"  # this exact NDK (ANDROID_NDK_HOME often points to another)
BT="$SDK/build-tools/35.0.0"
JAR="$SDK/platforms/android-33/android.jar"
RELEASE="${RELEASE:-0}"
if [ "$RELEASE" = 1 ]; then
  BUILD_TYPE=Release BUILD="$ROOT/build/android-release" DEBUG_FLAG=""
else
  BUILD_TYPE=RelWithDebInfo BUILD="$ROOT/build/android" DEBUG_FLAG="--debug-mode"
fi
STAGE="$ROOT/build/apk"
APK="${APK_OUT:-$ROOT/build/mhs3port.apk}"
PACKAGE="${PACKAGE:-}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2> /dev/null || echo 4)}"

for need in "$NDK/build/cmake/android.toolchain.cmake" "$BT/aapt2" "$JAR"; do
  [ -e "$need" ] || { echo "missing: $need (see README: Building)" >&2; exit 1; }
done
[ -d "$ROOT/third_party/eden/src/shader_recompiler" ] || { echo "run tools/setup.sh first" >&2; exit 1; }

mkdir -p "$BUILD"
# ccache: compiles hit its cache whenever a file and everything it includes are unchanged (the workflows keep the cache
# between runs). The launcher is always passed, so turning it off or on reconfigures instead of keeping a stale one.
LAUNCHER=""
if [ "${CCACHE:-1}" != 0 ] && command -v ccache > /dev/null; then LAUNCHER="$(command -v ccache)"; fi
GEN=()
if command -v ninja > /dev/null && { [ ! -f "$BUILD/CMakeCache.txt" ] || [ -f "$BUILD/build.ninja" ]; }; then GEN=(-G Ninja); fi
cmake -S "$ROOT/runtime" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_NDK="$NDK" \
  -DCMAKE_C_COMPILER_LAUNCHER="$LAUNCHER" -DCMAKE_CXX_COMPILER_LAUNCHER="$LAUNCHER" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static > /dev/null
if ! cmake --build "$BUILD" -j"$JOBS" > "$BUILD/build.log" 2>&1; then
  grep -E "error" "$BUILD/build.log" >&2 || tail -40 "$BUILD/build.log" >&2
  echo "build failed (full log: $BUILD/build.log)" >&2
  exit 1
fi

rm -rf "$STAGE"
mkdir -p "$STAGE/lib/arm64-v8a" "$STAGE/classes"
# The Java side (SetupActivity, GameActivity and its touch controls and settings menu): javac + d8 into classes.dex.
javac -Xlint:-options --release 11 -encoding UTF-8 -classpath "$JAR" -d "$STAGE/classes" $(find "$ROOT/android/java" -name '*.java')
"$BT/d8" --release --min-api 30 --lib "$JAR" --output "$STAGE" $(find "$STAGE/classes" -name '*.class')
# cat instead of cp: on macOS, cp (a file clone) of what the linker has just written can come out as zeros when the
# disk is nearly full (an APK that fails with "bad ELF magic"). Each copy is then compared with the original.
for so in libnier.so libnnsdk.so; do
  cat "$BUILD/$so" > "$STAGE/lib/arm64-v8a/$so"
  cmp -s "$BUILD/$so" "$STAGE/lib/arm64-v8a/$so" ||
    { echo "$so was not copied correctly: free some disk space and try again" >&2; exit 1; }
done
# libadrenotools' hooks (a GPU driver of the player's own, runtime/src/nnsdk/nvn/driver.h): they must be in nativeLibraryDir.
cp $(find "$BUILD/adrenotools" -name 'lib*hook*.so') "$STAGE/lib/arm64-v8a/"
"$BT/aapt2" compile --dir "$ROOT/android/res" -o "$STAGE/res.zip"
MANIFEST="$ROOT/android/AndroidManifest.xml" RENAME=()
if [ -n "$PACKAGE" ]; then
  MANIFEST="$STAGE/AndroidManifest.xml"
  sed "s|android:label=\"Monster Hunter Stories 3 port\"|android:label=\"${LABEL:-Monster Hunter Stories 3 port ($PACKAGE)}\"|" \
    "$ROOT/android/AndroidManifest.xml" > "$MANIFEST"
  RENAME=(--rename-manifest-package "$PACKAGE")
fi
# VERSION=0.2.0 (the release's tag): the app's version, and a version code that grows with it
VERSION_ARGS=()
if [[ "${VERSION:-}" =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)$ ]]; then
  CODE=$(( BASH_REMATCH[1] * 1000000 + BASH_REMATCH[2] * 1000 + BASH_REMATCH[3] ))
  VERSION_ARGS=(--version-name "$VERSION" --version-code "$CODE" --replace-version)
fi
"$BT/aapt2" link --manifest "$MANIFEST" -I "$JAR" -R "$STAGE/res.zip" --auto-add-overlay \
  "${RENAME[@]}" "${VERSION_ARGS[@]}" $DEBUG_FLAG -o "$STAGE/base.apk"
(cd "$STAGE" && zip -q -r base.apk lib classes.dex)
"$BT/zipalign" -f -p 4 "$STAGE/base.apk" "$STAGE/aligned.apk"

if [ -n "${KEYSTORE:-}" ]; then
  "$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass env:KS_PASS ${KEY_ALIAS:+--ks-key-alias "$KEY_ALIAS"} \
    --out "$APK" "$STAGE/aligned.apk"
else
  DEBUG_KS="$HOME/.android/debug.keystore"
  if [ ! -f "$DEBUG_KS" ]; then
    mkdir -p "$(dirname "$DEBUG_KS")"
    keytool -genkeypair -keystore "$DEBUG_KS" -storepass android -keypass android -alias androiddebugkey \
      -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" > /dev/null
  fi
  "$BT/apksigner" sign --ks "$DEBUG_KS" --ks-pass pass:android --key-pass pass:android --out "$APK" "$STAGE/aligned.apk"
fi
echo "$APK"
