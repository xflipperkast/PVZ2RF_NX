# QuickJS standalone core

Core from https://bellard.org/quickjs/quickjs-2026-06-04.tar.xz
(archive SHA-256 `b376e839b322978313d929fd20663b11ba58b75df5a46c126dd19ea2fa70ad2a`).
The MIT license and per-file pinned checksums are included.

APK64 links only the interpreter, regexp, Unicode, dtoa and utility sources.
The OS/filesystem modules and command-line program are not linked. Native forms
create a fresh context with memory, stack and execution limits. These sources
do not contain a browser, JIT, compositor, network or platform UI backend.

The Switch port disables OS atomics, uses portable newlib timezone conversion,
and disables the unused default allocator's usable-size query. APK64 supplies
a size-tracking allocator through `JS_NewRuntime2`; allocation limits therefore
track live bytes and do not depend on newlib's malloc internals.
