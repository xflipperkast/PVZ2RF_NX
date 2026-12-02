# Android system font assets

The NRO embeds unmodified fonts from AOSP `platform_frameworks_base`, tag
`android-2.3.7_r1`, `data/fonts`. This supplies the legacy Droid sans, serif,
monospace and CJK fallback faces requested by native Android font managers.
The originals and their complete Apache-2.0 notices are in
[`romfs/system/fonts`](../../romfs/system/fonts).

[`manifest.json`](../../romfs/system/fonts/manifest.json) records each source
file's size and SHA-256. Builds use these vendored bytes without downloading
fonts. Guest `/system/fonts` and legacy `/fonts` resolve to the NRO's read-only
RomFS namespace; `ANDROID_ROOT` defaults to `/system` for native discovery.
The provider supplies these eight legacy faces. Modern Roboto/Noto family
configuration and additional scripts are separate coverage gaps.

Run `python3 tools/system_fonts/verify.py` to check source hashes and notices.
Add `--nro APK64.nro` to validate the actual NRO asset section, RomFS paths and
complete embedded bytes. The normal Switch build runs both checks and tracks
asset files, directories and Makefile changes when deciding to repackage.
`tests/native_imports/system_font_regression.py` also opens these paths through
production code and rasterizes glyphs with the installed host FreeType library.
