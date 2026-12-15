#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
VERSION=${VERSION:-0.1.0~test4}
case "$VERSION" in ''|*[!a-zA-Z0-9.+:~\-]*) echo 'Invalid VERSION' >&2; exit 2;; esac
[ "$(dpkg --print-architecture)" = arm64 ] || { echo 'Build on ARM64 Debian' >&2; exit 2; }
for tool in g++ pkg-config dpkg-deb dpkg-shlibdeps readelf; do
  command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 2; }
done
pkg-config --exists sdl2 glesv2 egl || { echo 'Missing SDL2/GLES2/EGL development packages' >&2; exit 2; }
for f in src/spike.cpp src/vjzero_web.h src/vjzero_runtime.h packaging/vjzero.desktop packaging/vjzero.png; do
  [ -f "$ROOT/$f" ] || { echo "Missing $f" >&2; exit 2; }
done
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT HUP INT TERM
STAGE="$WORK/stage"
mkdir -p "$STAGE/DEBIAN" "$STAGE/usr/bin" \
  "$STAGE/usr/share/applications" "$STAGE/usr/share/APPLaunch/applications" \
  "$STAGE/usr/share/icons/hicolor/128x128/apps" "$STAGE/usr/share/doc/vjzero" \
  "$WORK/buildmeta/debian"
g++ -O2 -std=c++17 -Wall -Wextra -pthread -I"$ROOT/src" \
  -o "$STAGE/usr/bin/vjzero" "$ROOT/src/spike.cpp" \
  $(pkg-config --cflags --libs sdl2 glesv2 egl)
readelf -h "$STAGE/usr/bin/vjzero" | grep -q 'AArch64' || { echo 'Not AArch64' >&2; exit 2; }
install -m 644 "$ROOT/packaging/vjzero.desktop" "$STAGE/usr/share/APPLaunch/applications/vjzero.desktop"
install -m 644 "$ROOT/packaging/vjzero.desktop" "$STAGE/usr/share/applications/vjzero.desktop"
install -m 644 "$ROOT/packaging/vjzero.png" "$STAGE/usr/share/icons/hicolor/128x128/apps/vjzero.png"
printf '%s\n' 'Experimental vjZero build. No privileged post-install scripts.' > "$STAGE/usr/share/doc/vjzero/README"
cat > "$WORK/buildmeta/debian/control" <<'META'
Source: vjzero
Section: video
Priority: optional
Maintainer: vjZero development <vjzero@example.invalid>
Standards-Version: 4.6.0

Package: vjzero
Architecture: any
Description: Experimental video mixer
META
DEPS=$(cd "$WORK/buildmeta" && dpkg-shlibdeps -O -e"$STAGE/usr/bin/vjzero" | sed -n 's/^shlibs:Depends=//p')
[ -n "$DEPS" ] || { echo 'Could not resolve shared-library dependencies' >&2; exit 2; }
cat > "$STAGE/DEBIAN/control" <<CTRL
Package: vjzero
Version: $VERSION
Section: video
Priority: optional
Architecture: arm64
Maintainer: vjZero development <vjzero@example.invalid>
Depends: $DEPS
Description: Experimental vjZero video mixing application
 Lightweight four-layer video mixer with optional browser control.
CTRL
find "$STAGE" -type d -exec chmod 755 {} +
find "$STAGE" -type f -exec chmod 644 {} +
chmod 755 "$STAGE/usr/bin/vjzero"
OUT="$ROOT/vjzero_${VERSION}_arm64.deb"
[ ! -e "$OUT" ] || { echo "Refusing to overwrite $OUT" >&2; exit 2; }
dpkg-deb --build --root-owner-group "$STAGE" "$OUT"
printf 'Created %s\n' "$OUT"
dpkg-deb --contents "$OUT"
