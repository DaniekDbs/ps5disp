#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
DIRECT_DIR="$(cd "$DIR/.." && pwd)"
BUILD="$DIR/build"

ANDROID_SDK_ROOT="${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}"
NDK="${NDK:-$ANDROID_SDK_ROOT/ndk/27.2.12479018}"
BUILD_TOOLS="${BUILD_TOOLS:-$ANDROID_SDK_ROOT/build-tools/34.0.0}"
PLATFORM_JAR="${PLATFORM_JAR:-$ANDROID_SDK_ROOT/platforms/android-34/android.jar}"
JAVA_HOME="${JAVA_HOME:-$HOME/Android/amazon-corretto-17.0.21.1.2-linux-x64}"

JAVAC="$JAVA_HOME/bin/javac"
KEYTOOL="$JAVA_HOME/bin/keytool"
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang++"
STRIP="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

rm -rf "$BUILD/classes" "$BUILD/dex" "$BUILD/pkg" "$BUILD/gen" "$BUILD/Ps5DispDirect.unsigned.apk" "$BUILD/Ps5DispDirect.aligned.apk" "$BUILD/Ps5DispDirect.apk"
mkdir -p "$BUILD/classes" "$BUILD/dex" "$BUILD/pkg/lib/arm64-v8a" "$BUILD/gen"

echo "[1/6] Compiling libps5disp_direct.so (arm64-v8a)..."
"$CXX" -O2 -std=c++17 -Wall -Wextra -Werror -fPIC -shared -static-libstdc++ \
  -I"$DIRECT_DIR" \
  -o "$BUILD/pkg/lib/arm64-v8a/libps5disp_direct.so" \
  "$DIR/jni/ps5disp_direct_jni.cpp" \
  -lmediandk -laaudio -landroid -llog
"$STRIP" --strip-unneeded "$BUILD/pkg/lib/arm64-v8a/libps5disp_direct.so"

echo "[2/6] Linking manifest with aapt2..."
"$AAPT2" link \
  -I "$PLATFORM_JAR" \
  --manifest "$DIR/AndroidManifest.xml" \
  -o "$BUILD/Ps5DispDirect.unsigned.apk"

echo "[3/6] Compiling Java sources..."
mapfile -t JAVA_FILES < <(find "$DIR/src" -name '*.java')
"$JAVAC" -source 11 -target 11 \
  -cp "$PLATFORM_JAR" \
  -d "$BUILD/classes" \
  "${JAVA_FILES[@]}"

echo "[4/6] Dexing bytecode with d8..."
mapfile -t CLASS_FILES < <(find "$BUILD/classes" -name '*.class')
PATH="$JAVA_HOME/bin:$PATH" "$D8" --min-api 31 --lib "$PLATFORM_JAR" --output "$BUILD/dex" "${CLASS_FILES[@]}"

echo "[5/6] Packaging classes.dex + libps5disp_direct.so..."
cp "$BUILD/dex/classes.dex" "$BUILD/pkg/classes.dex"
(cd "$BUILD/pkg" && zip -q -r "$BUILD/Ps5DispDirect.unsigned.apk" classes.dex lib/)
"$ZIPALIGN" -f -p 4 "$BUILD/Ps5DispDirect.unsigned.apk" "$BUILD/Ps5DispDirect.aligned.apk"

KEYSTORE="$BUILD/debug.keystore"
if [[ ! -f "$KEYSTORE" ]]; then
  "$KEYTOOL" -genkeypair -v \
    -keystore "$KEYSTORE" \
    -storepass android -keypass android \
    -alias androiddebugkey \
    -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=PS5Disp Debug,O=ps5disp,C=US" >/dev/null 2>&1
fi

echo "[6/6] Signing and verifying APK..."
PATH="$JAVA_HOME/bin:$PATH" "$APKSIGNER" sign \
  --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
  --out "$BUILD/Ps5DispDirect.apk" \
  "$BUILD/Ps5DispDirect.aligned.apk"

PATH="$JAVA_HOME/bin:$PATH" "$APKSIGNER" verify --print-certs "$BUILD/Ps5DispDirect.apk"
ls -lh "$BUILD/Ps5DispDirect.apk"
