#!/bin/sh
# Read-only inventory. Does not modify or delete files.
set -eu
ROOT=${1:-.}
[ -d "$ROOT" ] || { echo "Not a directory: $ROOT" >&2; exit 2; }
printf '\n== Source and build scripts ==\n'
find "$ROOT" -maxdepth 2 -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.sh' \) -printf '%P\t%s bytes\n' | sort
printf '\n== Debian packages ==\n'
find "$ROOT" -maxdepth 2 -type f -name '*.deb' -printf '%P\t%s bytes\n' | sort
printf '\n== Media and config counts (no contents) ==\n'
for name in loops scenes mixes shows; do
 if [ -d "$ROOT/$name" ]; then
  printf '%s: ' "$name"
  find "$ROOT/$name" -type f | wc -l
 fi
done
for name in config.cfg keymap.cfg; do
 [ ! -f "$ROOT/$name" ] || printf 'PRIVATE CONFIG: %s\n' "$name"
done
printf '\n== Deprecated launcher scripts ==\n'
find "$ROOT" -maxdepth 2 -type f -name 'install_app.sh' -print
printf '\nNo changes made.\n'
