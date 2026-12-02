#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
base=fd9d8b7c18807621ff34496e0373c688fef4c19b
signature=$(sha256sum runtime.patch)
runtime=.cache/runtime
if [[ -f "$runtime/.signature" && $(<"$runtime/.signature") == "$base $signature" ]]; then
    [[ -e "$runtime/third_party" ]] || ln -s ../../third_party "$runtime/third_party"
    exit 0
fi

mkdir -p .cache
staging=$(mktemp -d .cache/runtime.XXXXXX)
git -C ../../.. archive "$base" source include | tar -xf - -C "$staging"
patch --batch --forward --no-backup-if-mismatch -s -d "$staging" -p1 < runtime.patch
ln -s ../../../source/port "$staging/source/port"
ln -s ../../third_party "$staging/third_party"
printf '%s %s\n' "$base" "$signature" > "$staging/.signature"
if [[ -e "$runtime" ]]; then
    saved=$(mktemp -d .cache/runtime.previous.XXXXXX)
    mv "$runtime" "$saved/runtime"
fi
mv "$staging" "$runtime"
