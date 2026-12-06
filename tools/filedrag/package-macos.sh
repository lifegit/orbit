#!/bin/bash
# SPDX-License-Identifier: MIT
# Build a self-contained, development-signed Orbit.app (Qt bundled) and zip it.
# usage: package-macos.sh [--dev] <build-dir> <out-dir> "<codesign identity>" [source-cache]
#
# Without --dev this packages a release: the tree must be clean and HEAD tagged
# v*, and the legal documents and matching source archive are bundled.
# --dev packages any build for testing on your own Macs: no legal documents, no
# source archive, nothing to publish.
set -euo pipefail
DEV=0
if [ "${1:-}" = "--dev" ]; then
  DEV=1
  shift
fi
BUILD=$1
OUT=$2
ID=$3
SOURCE_CACHE=${4:-"$BUILD/compliance-sources"}
COMPLIANCE="$(dirname "$0")/../compliance/macos.py"
DEPLOYQT=$(sed -n 's/^DEPLOYQT:[^=]*=//p' "$BUILD/CMakeCache.txt")
if [ ! -x "$DEPLOYQT" ]; then
  echo "error: macdeployqt was not found for the Qt used to build Orbit" >&2
  exit 1
fi
APP="$OUT/Orbit.app"

rm -rf "$OUT"
cmake --install "$BUILD" --prefix "$OUT" > "$OUT.install.log" 2>&1
ARCH=$(lipo -archs "$APP/Contents/MacOS/Orbit")
case "$ARCH" in
  arm64|x86_64) ;;
  *) echo "error: unsupported Orbit architecture: $ARCH" >&2; exit 1 ;;
esac
ZIP="Orbit-macos-$ARCH.zip"
SOURCE_ASSET="Orbit-sources-macos-$ARCH.tar.gz"

DEPLOY_OPTIONS=("-codesign=$ID")
SIGN_OPTIONS=(--timestamp=none)
if [ "$DEV" != 1 ]; then
  DEPLOY_OPTIONS+=(-hardened-runtime)
  SIGN_OPTIONS+=(--options runtime)
fi
"$DEPLOYQT" "$APP" "-executable=$APP/Contents/MacOS/orbit-core" "${DEPLOY_OPTIONS[@]}" > "$OUT.deployqt.log" 2>&1

# Homebrew ships QtSvg in its own keg; macdeployqt misses it (needed by the svg plugins)
SVG="$APP/Contents/Frameworks/QtSvg.framework"
if [ ! -d "$SVG" ]; then
  QTBASE_OPT=$(brew --prefix qtbase)
  QTSVG=$(brew --prefix qtsvg)
  ditto "$QTSVG/lib/QtSvg.framework" "$SVG"
  rm -rf "$SVG/Headers" "$SVG/Versions/A/Headers"
  install_name_tool -id @rpath/QtSvg.framework/Versions/A/QtSvg \
    -change "$QTBASE_OPT/lib/QtGui.framework/Versions/A/QtGui" @rpath/QtGui.framework/Versions/A/QtGui \
    -change "$QTBASE_OPT/lib/QtCore.framework/Versions/A/QtCore" @rpath/QtCore.framework/Versions/A/QtCore \
    "$SVG/Versions/A/QtSvg" 2>/dev/null
fi

# The linker's debug map records the absolute path of every object file, i.e.
# the builder's home directory. Drop it before the binaries are (re)signed below.
for bin in Orbit orbit-core orbit-drag-helper; do
  strip -S "$APP/Contents/MacOS/$bin"
done

# Verify every shipped library and install legal/source-access documents before
# sealing the app. The matching source archive is emitted alongside Orbit.zip.
if [ "$DEV" = 1 ]; then
  echo "dev package: no legal documents or source archive, not for release" >&2
else
  python3 "$COMPLIANCE" bundle --app "$APP" --cache "$SOURCE_CACHE" --output "$OUT"
fi

codesign --force --sign "$ID" "${SIGN_OPTIONS[@]}" "$SVG"
codesign --force --sign "$ID" "${SIGN_OPTIONS[@]}" --preserve-metadata=entitlements "$APP/Contents/MacOS/orbit-core"
codesign --force --sign "$ID" "${SIGN_OPTIONS[@]}" "$APP/Contents/MacOS/orbit-drag-helper"
codesign --force --sign "$ID" "${SIGN_OPTIONS[@]}" --preserve-metadata=entitlements "$APP"
codesign --verify --deep --strict "$APP"

if find "$APP" -type f -perm +111 -exec otool -L {} \; 2>/dev/null | grep -E "/opt/homebrew|/usr/local" >/dev/null; then
  echo "error: bundle still references Homebrew libraries" >&2
  exit 1
fi

(cd "$OUT" && ditto -c -k --keepParent Orbit.app "$ZIP")
# Keep the historical local installer name, with the release name in checksums.
cp "$OUT/$ZIP" "$OUT/Orbit.zip"
if [ "$DEV" = 1 ]; then
  (cd "$OUT" && shasum -a 256 "$ZIP" > SHA256SUMS)
else
  (cd "$OUT" && shasum -a 256 "$ZIP" "$SOURCE_ASSET" > SHA256SUMS)
fi
echo "$OUT/Orbit.zip"
