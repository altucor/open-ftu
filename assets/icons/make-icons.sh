#!/bin/bash
# Regenerates the committed PNG/ICNS files from the SVG sources. macOS only; needs swiftc.
#   icon.svg        app and driver icon (64 px and up)
#   icon-small.svg  simplified icon for 16 and 32 px
#   banner.svg      wide banner, the front panel (README header); written by gen-banner.py
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
swiftc -O render.swift -o "$tmp/render"
r() { "$tmp/render" "$1" "$2" "$3" "$4"; }
set_dir="$tmp/AppIcon.iconset"; mkdir -p "$set_dir"
for spec in 16:icon_16x16 32:icon_16x16@2x 32:icon_32x32; do
  r icon-small.svg "$set_dir/${spec#*:}.png" "${spec%%:*}" "${spec%%:*}"
done
for spec in 64:icon_32x32@2x 128:icon_128x128 256:icon_128x128@2x 256:icon_256x256 \
            512:icon_256x256@2x 512:icon_512x512 1024:icon_512x512@2x; do
  r icon.svg "$set_dir/${spec#*:}.png" "${spec%%:*}" "${spec%%:*}"
done
iconutil -c icns "$set_dir" -o AppIcon.icns
r icon.svg icon-1024.png 1024 1024
r banner.svg banner.png 2400 360
echo "wrote AppIcon.icns icon-1024.png banner.png"
