#!/usr/bin/env bash
#
# Rebuild the decoded apktool project, make it installable on a modern
# Android / Quest device, and (optionally) install it + push the OBB.
#
# Why each step exists (all three bit us once):
#   1. apktool output is UNSIGNED           -> INSTALL_PARSE_FAILED_NO_CERTIFICATES
#   2. apktool COMPRESSES resources.arsc     -> Failure [-124] (R+ needs it stored+aligned)
#   3. targetSdk>=30 needs v2/v3 signature   -> jarsigner (v1 only) is not enough
#
# Usage:
#   ./build-sign-install.sh              # rebuild + sign only -> tools/out.apk
#   ./build-sign-install.sh install      # also `adb install -r`
#   ./build-sign-install.sh install obb  # also push the OBB (edit OBB_SRC below)
#
set -euo pipefail

PROJ="$(cd "$(dirname "$0")" && pwd)"
T="$PROJ/tools"
PKG="net.recflare.RecFlare"
VC="2106701"                     # app versionCode (from apktool.yml); used for OBB name
OBB_SRC="/home/devin/x/main.3715161.com.AgainstGravity.RecRoom.obb"   # <- your OBB file

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
REBUILT="$WORK/rebuilt.apk"
ALIGNED="$WORK/aligned.apk"
OUT="$T/out.apk"

echo ">> [1/4] apktool build"
java -jar "$T/apktool.jar" build "$PROJ" -o "$REBUILT"

echo ">> [2/4] re-store resources.arsc uncompressed (R+ requirement)"
( cd "$WORK" && unzip -oq "$REBUILT" resources.arsc )
zip -dq "$REBUILT" resources.arsc
( cd "$WORK" && zip -X -0 -q "$REBUILT" resources.arsc )

echo ">> [3/4] zipalign (4-byte, page-align .so)"
"$T/zipalign" -p -f 4 "$REBUILT" "$ALIGNED"

echo ">> [4/4] apksigner (v2+v3) with tools/debug.keystore"
java -jar "$T/lib/apksigner.jar" sign \
  --ks "$T/debug.keystore" --ks-key-alias recflare \
  --ks-pass pass:android --key-pass pass:android \
  --out "$OUT" "$ALIGNED"
java -jar "$T/lib/apksigner.jar" verify --print-certs "$OUT" >/dev/null && echo "   signature OK"
echo ">> built: $OUT"

if [[ "${1:-}" == "install" || "${2:-}" == "install" ]]; then
  echo ">> adb install -r"
  adb install -r "$OUT"
fi

if [[ "${1:-}" == "obb" || "${2:-}" == "obb" ]]; then
  echo ">> pushing OBB as main.$VC.$PKG.obb"
  adb shell mkdir -p "/sdcard/Android/obb/$PKG"
  adb push "$OBB_SRC" "/sdcard/Android/obb/$PKG/main.$VC.$PKG.obb"
fi

echo ">> done."
