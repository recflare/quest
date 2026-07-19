#!/usr/bin/env bash
#
# Compile the native hook library (libvrsupport.so) and inject it into the game's
# libmain.so, then copy both into the decoded apktool project.
#
# Prereqs (see README): Android NDK r27c, python3 + LIEF, a decoded apktool project
# with the original arm64 libs.
#
# Env (with defaults):
#   ANDROID_NDK        NDK root                         (~/x/ndk/android-ndk-r27c)
#   RECFLARE_PROJECT   decoded apktool project root     (~/x/recflare-pure)
#   PRISTINE_LIBMAIN   an unmodified libmain.so to inject into
#                      (defaults to the project's, so re-runs are idempotent only if
#                       you keep a pristine copy -- see README)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/../src"

ANDROID_NDK="${ANDROID_NDK:-$HOME/x/ndk/android-ndk-r27c}"
RECFLARE_PROJECT="${RECFLARE_PROJECT:-$HOME/x/recflare-pure}"
ABI_DIR="$RECFLARE_PROJECT/lib/arm64-v8a"
PRISTINE_LIBMAIN="${PRISTINE_LIBMAIN:-$ABI_DIR/libmain.orig.so}"

CLANG="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++"
[ -x "$CLANG" ] || { echo "clang not found at $CLANG -- set ANDROID_NDK"; exit 1; }

echo ">> [1/3] compile libvrsupport.so"
"$CLANG" -shared -fPIC -O2 -fno-exceptions -fno-rtti -static-libstdc++ \
  -o "$ABI_DIR/libvrsupport.so" \
  "$SRC/recflare_hook.cpp" "$SRC/And64InlineHook.cpp" -llog

echo ">> [2/3] ensure a pristine libmain.so to inject into"
if [ ! -f "$PRISTINE_LIBMAIN" ]; then
  # First run: stash the current libmain.so as the pristine copy. This assumes the
  # project's libmain.so is currently unmodified. If it already has the DT_NEEDED,
  # extract a fresh one from the original store APK instead (see README).
  cp "$ABI_DIR/libmain.so" "$PRISTINE_LIBMAIN"
  echo "   stashed pristine libmain -> $PRISTINE_LIBMAIN"
fi

echo ">> [3/3] inject libvrsupport.so as first DT_NEEDED of libmain.so"
python3 "$HERE/inject.py" "$PRISTINE_LIBMAIN" "$ABI_DIR/libmain.so"

echo ">> done. libvrsupport.so + patched libmain.so are in $ABI_DIR"
echo "   next: scripts/build-sign-install.sh install"
