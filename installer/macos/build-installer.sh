#!/bin/bash
# Builds open-ftu-<version>.pkg (driver, mixer app, command-line tools) and a .dmg around it.
#
#   build-installer.sh <cmake build dir> <output dir>
#
# Env: FTU_VERSION, FTU_VERSION_FULL, FTU_VERSION_FILE, FTU_BUNDLE_ID_PREFIX (set by the CMake
#      'installer' target),
#      FTU_INSTALLER_IDENTITY  optional "Developer ID Installer: ..." to sign the pkg.
# Needs no root: files are staged with `cmake --install --prefix`.
set -euo pipefail
export COPYFILE_DISABLE=1

BUILD=$(cd "$1" && pwd)
OUT=$(mkdir -p "$2" && cd "$2" && pwd)
rm -f "$OUT"/open-ftu-*.pkg "$OUT"/open-ftu-*.dmg   # no stale builds next to the new ones
HERE=$(cd "$(dirname "$0")" && pwd)
VERSION=${FTU_VERSION:?}                       # x.y.z: package versions must be numeric
FULL=${FTU_VERSION_FULL:-$VERSION}             # 1.0.0+abc1234: shown to people
FILEV=${FTU_VERSION_FILE:-$VERSION}            # 1.0.0-abc1234: file names
PREFIX=${FTU_BUNDLE_ID_PREFIX:-org.openftu}
WORK="$BUILD/installer-work"

rm -rf "$WORK"
mkdir -p "$WORK/pkgs"

component() {   # name, install-location-relative stage, scripts dir (optional)
  local name=$1 scripts=${2:-}
  local root="$WORK/stage/$name"
  cmake --install "$BUILD" --component "$name" --prefix "$root" >/dev/null
  xattr -cr "$root"          # no extended attributes, so no ._ AppleDouble files in the payload
  # Bundles must land where they belong, never "relocated" to a copy found elsewhere on disk.
  pkgbuild --analyze --root "$root" "$WORK/$name.plist" >/dev/null
  local n
  n=$(/usr/libexec/PlistBuddy -c "Print" "$WORK/$name.plist" | grep -c "RootRelativeBundlePath" || true)
  for ((i = 0; i < n; i++)); do
    for key in BundleIsRelocatable BundleIsVersionChecked; do   # install exactly here, even over a newer copy
      /usr/libexec/PlistBuddy -c "Delete :$i:$key" "$WORK/$name.plist" 2>/dev/null || true
      /usr/libexec/PlistBuddy -c "Add :$i:$key bool false" "$WORK/$name.plist"
    done
  done
  local args=(--root "$root" --component-plist "$WORK/$name.plist" --identifier "$PREFIX.pkg.$name"
              --version "$VERSION" --install-location /)
  [ -n "$scripts" ] && args+=(--scripts "$scripts")
  pkgbuild "${args[@]}" "$WORK/pkgs/$name.pkg" >/dev/null
  echo "  component $name: $(du -sh "$WORK/pkgs/$name.pkg" | cut -f1)"
}

echo "== staging components"
component driver "$HERE/scripts/driver"
if [ -d "$BUILD/bin/FTU Mixer.app" ]; then component mixer; HAVE_MIXER=1; else HAVE_MIXER=0; fi
component tools

echo "== product archive"
sed -e "s/@VERSION@/$VERSION/g" -e "s/@FULL_VERSION@/$FULL/g" -e "s/@PREFIX@/$PREFIX/g" "$HERE/distribution.xml.in" > "$WORK/distribution.xml"
if [ "$HAVE_MIXER" = 0 ]; then
  # Drop the mixer choice if the app was not built.
  sed -i '' -e '/<line choice="mixer"\/>/d' -e '/<choice id="mixer"/,/<\/choice>/d' -e '/pkg.mixer/d' "$WORK/distribution.xml"
fi
mkdir -p "$WORK/resources"
cp "$HERE/resources/"* "$WORK/resources/"
cp "$HERE/../../LICENSE" "$WORK/resources/License.txt"
PKG="$OUT/open-ftu-$FILEV.pkg"
productbuild --distribution "$WORK/distribution.xml" --package-path "$WORK/pkgs" --resources "$WORK/resources" "$WORK/unsigned.pkg" >/dev/null
if [ -n "${FTU_INSTALLER_IDENTITY:-}" ]; then
  productsign --sign "$FTU_INSTALLER_IDENTITY" "$WORK/unsigned.pkg" "$PKG"
else
  mv "$WORK/unsigned.pkg" "$PKG"
fi
echo "  $PKG"

echo "== disk image"
DMGROOT="$WORK/dmg"
mkdir -p "$DMGROOT"
cp "$PKG" "$DMGROOT/Install open-ftu.pkg"
cp "$HERE/scripts/uninstall.sh" "$DMGROOT/Uninstall open-ftu.command"
chmod +x "$DMGROOT/Uninstall open-ftu.command"
cp "$HERE/resources/ReadMe.txt" "$DMGROOT/ReadMe.txt"
DMG="$OUT/open-ftu-$FILEV.dmg"
rm -f "$DMG"
# Build it writable first, to give the mounted volume the app icon, then compress.
ICNS="$HERE/../../assets/icons/AppIcon.icns"
hdiutil create -quiet -volname "open-ftu $FULL" -srcfolder "$DMGROOT" -fs HFS+ -format UDRW "$WORK/rw.dmg"
MNT=$(hdiutil attach -nobrowse -noautoopen -readwrite "$WORK/rw.dmg" | awk -F'\t' '/\/Volumes\//{print $NF}')
if [ -n "$MNT" ] && [ -f "$ICNS" ] && command -v SetFile >/dev/null; then
  cp "$ICNS" "$MNT/.VolumeIcon.icns"
  SetFile -c icnC "$MNT/.VolumeIcon.icns"
  SetFile -a C "$MNT"
fi
[ -n "$MNT" ] && hdiutil detach -quiet "$MNT"
hdiutil convert -quiet "$WORK/rw.dmg" -format UDZO -o "$DMG"
echo "  $DMG"
