#!/usr/bin/env bash
#
# Decode a pristine Rec Room store APK into a working project: apktool decode, rename
# the manifest package (so it coexists with the store app and avoids duplicate
# permission/authority collisions), and add the LAUNCHER category so it shows in the
# Quest library. Leaves lib/arm64-v8a/libmain.so pristine for build-hook.sh to inject.
#
# Usage:  prepare-project.sh <original-store.apk> [project-dir]
#
# Env:
#   TOOLS        dir with apktool.jar        (default: <repo>/tools)
#   PROJECT      output project dir          (default: <repo>/build/project)
#   CONFIG       recflare.cfg                (default: <repo>/recflare.cfg)
#   OLD_PKG      original package            (com.AgainstGravity.RecRoom)
#   NEW_PKG      renamed package             (recflare.cfg "Package Name", else net.recflare.RecFlare)
#   DEBUGGABLE   1 to set android:debuggable (default: 0)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"

APK="${1:?usage: prepare-project.sh <original-store.apk> [project-dir]}"
PROJECT="${2:-${PROJECT:-$REPO/build/project}}"
TOOLS="${TOOLS:-$REPO/tools}"
CONFIG="${CONFIG:-$REPO/recflare.cfg}"
OLD_PKG="${OLD_PKG:-com.AgainstGravity.RecRoom}"
# Package Name from recflare.cfg wins; else NEW_PKG env; else the default.
NEW_PKG="${NEW_PKG:-$(python3 "$HERE/cfg-get.py" "$CONFIG" "Package Name")}"
NEW_PKG="${NEW_PKG:-net.recflare.RecFlare}"
DEBUGGABLE="${DEBUGGABLE:-0}"

[ -f "$APK" ]                || { echo "APK not found: $APK"; exit 1; }
[ -f "$TOOLS/apktool.jar" ]  || { echo "apktool.jar not found in $TOOLS"; exit 1; }

echo ">> decoding $APK -> $PROJECT"
rm -rf "$PROJECT"
mkdir -p "$(dirname "$PROJECT")"
java -jar "$TOOLS/apktool.jar" decode -f -o "$PROJECT" "$APK"

M="$PROJECT/AndroidManifest.xml"

echo ">> rename package $OLD_PKG -> $NEW_PKG (package attr, C2D permission, authorities)"
sed -i "s/${OLD_PKG//./\\.}/${NEW_PKG}/g" "$M"

echo ">> add LAUNCHER category (so it launches from the Quest library)"
if ! grep -q 'android.intent.category.LAUNCHER' "$M"; then
  if grep -q 'android.intent.category.INFO' "$M"; then
    sed -i 's#\(<category android:name="android.intent.category.INFO"/>\)#\1\n                <category android:name="android.intent.category.LAUNCHER"/>#' "$M"
  else
    sed -i 's#\(<action android:name="android.intent.action.MAIN"/>\)#\1\n                <category android:name="android.intent.category.LAUNCHER"/>#' "$M"
  fi
fi

if [ "$DEBUGGABLE" = "1" ] && ! grep -q 'android:debuggable' "$M"; then
  echo ">> set android:debuggable=true"
  sed -i 's/<application /<application android:debuggable="true" /' "$M"
fi

echo ">> package now: $(grep -oE 'package="[^"]*"' "$M")"
echo ">> project ready at $PROJECT"
echo "   next: scripts/build-hook.sh"
