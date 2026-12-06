#!/bin/bash
set -euo pipefail
output="${1:-$(dirname "$0")/orbit-ble-probe}"
source_dir="$(cd "$(dirname "$0")" && pwd)"
scratch=$(mktemp -d -t orbit-ble-build)
trap 'rm -rf "$scratch"' EXIT
for arch in x86_64 arm64; do
    xcrun swiftc -O -target "$arch-apple-macos13.0" "$source_dir/probe.swift" \
        -Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker "$source_dir/Info.plist" \
        -o "$scratch/$arch"
done
lipo -create "$scratch/x86_64" "$scratch/arm64" -output "$output"
codesign --force --sign - "$output"
