#!/bin/sh
# Repackage the already device-tested ARM64 vjZero binary without recompiling it.
set -eu
if [ "$#" -ne 1 ]; then
    echo "Usage: $0 /path/to/vjzero_0.1.0~test2_arm64.deb" >&2
    exit 2
fi
INPUT=$(realpath "$1")
[ -f "$INPUT" ] || { echo "Package not found: $INPUT" >&2; exit 2; }
for tool in dpkg-deb dpkg; do command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 2; }; done
PKG=$(dpkg-deb -f "$INPUT" Package)
ARCH=$(dpkg-deb -f "$INPUT" Architecture)
[ "$PKG" = vjzero ] && [ "$ARCH" = arm64 ] || {
    echo "Refusing unexpected package: $PKG ($ARCH)" >&2; exit 2;
}
OLD_VERSION=$(dpkg-deb -f "$INPUT" Version)
NEW_VERSION=${NEW_VERSION:-0.1.0~test3}
if ! dpkg --validate-pkgname vjzero >/dev/null 2>&1; then
    echo "Invalid package name" >&2; exit 2
fi
if ! dpkg --compare-versions "$NEW_VERSION" gt "$OLD_VERSION"; then
    echo "NEW_VERSION must be greater than $OLD_VERSION" >&2; exit 2
fi
OUT="$(pwd)/vjzero_${NEW_VERSION}_arm64.deb"
[ ! -e "$OUT" ] || { echo "Refusing to overwrite $OUT" >&2; exit 2; }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT HUP INT TERM
dpkg-deb --raw-extract "$INPUT" "$WORK"
[ -f "$WORK/usr/bin/vjzero" ] || { echo "Missing executable" >&2; exit 1; }
[ -f "$WORK/DEBIAN/control" ] || { echo "Missing package control" >&2; exit 1; }
[ -f "$WORK/usr/share/icons/hicolor/128x128/apps/vjzero.png" ] || {
    echo "Missing supplied app icon" >&2; exit 1;
}
# Build-only metadata must not ship.
rm -rf "$WORK/buildmeta"
# Both standard desktop discovery and Gh0st's APPLaunch discovery.
mkdir -p "$WORK/usr/share/applications" "$WORK/usr/share/APPLaunch/applications"
cat > "$WORK/usr/share/APPLaunch/applications/vjzero.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=vjZero
Comment=Low-fi live visual mixer
Exec=/usr/bin/vjzero --mode cardputer --web
Icon=/usr/share/icons/hicolor/128x128/apps/vjzero.png
Terminal=false
X-Gh0st-Background=true
DESKTOP
cp "$WORK/usr/share/APPLaunch/applications/vjzero.desktop" \
   "$WORK/usr/share/applications/vjzero.desktop"
# Normalised ownership and file permissions; no symlink traversal.
find "$WORK" -type d -exec chmod 755 {} +
find "$WORK" -type f -exec chmod 644 {} +
chmod 755 "$WORK/usr/bin/vjzero"
# Ensure the package metadata is not group-writable.
chmod 644 "$WORK/DEBIAN/control"
# Keep dependencies and installed binary unchanged, update version only.
sed -i "s/^Version:.*/Version: $NEW_VERSION/" "$WORK/DEBIAN/control"
grep -Fx "Version: $NEW_VERSION" "$WORK/DEBIAN/control" >/dev/null || {
    echo "Version update failed" >&2; exit 1;
}
dpkg-deb --build --root-owner-group "$WORK" "$OUT"
echo "\nCreated: $OUT"
echo "\nPackage contents:"
dpkg-deb --contents "$OUT"
echo "\nPackage metadata:"
dpkg-deb --info "$OUT"
