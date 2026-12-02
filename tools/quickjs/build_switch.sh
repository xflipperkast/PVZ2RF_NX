#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SDK="${DEVKITPRO:-/opt/devkitpro}"
SRC="$ROOT/third_party/quickjs"
OUT="$ROOT/.cache/quickjs-switch"
(cd "$SRC" && sha256sum -c SHA256SUMS >/dev/null)
mkdir -p "$OUT/lib" "$OUT/obj"
for file in quickjs dtoa libregexp libunicode cutils; do
  object="$OUT/obj/$file.o"
  if [[ ! -e "$object" ]] || find "$SRC" -type f -newer "$object" -print -quit | read -r _; then
    "$SDK/devkitA64/bin/aarch64-none-elf-gcc" -std=gnu11 -O2 -w -fwrapv -fno-strict-aliasing \
      -ffunction-sections -fdata-sections -fPIE -march=armv8-a+crc+crypto -mtp=soft \
      -D_GNU_SOURCE -D__SWITCH__ -DCONFIG_VERSION='"2026-06-04"' -I"$SRC" -c "$SRC/$file.c" -o "$object"
  fi
done
"$SDK/devkitA64/bin/aarch64-none-elf-ar" rcs "$OUT/lib/libquickjs.a" "$OUT"/obj/*.o
echo 'QuickJS standalone core: pinned sources verified, no libc/OS JavaScript module'
