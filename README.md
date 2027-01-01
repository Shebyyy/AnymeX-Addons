# AnymeX Add-ons

Optional add-ons for AnymeX. The app reads this repository directly (raw GitHub
URLs, no releases required), so installing an add-on keeps the base app small.

```text
addons.json                       index of add-ons (id, version, platforms)
add-on/<id>/manifest.json         version + per-platform files + SHA-256
add-on/<id>/bin/<platform>/...    built binaries
add-on/<id>/build/...             build scripts and pinned versions
tools/gen_manifest.py             regenerates addons.json and manifest.json
.github/workflows/                CI that builds and publishes binaries
```

Platform keys: `android-arm64-v8a`, `android-armeabi-v7a`, `android-x86_64`,
`windows-x64`, `linux-x64`, `macos-arm64`, `macos-x64`.

iOS is intentionally absent because iOS does not allow executing downloaded
binaries; AnymeX uses its built-in pure-Dart download engine on iOS.

## FFmpeg Media Engine (`add-on/ffmpeg`)

Built from official FFmpeg source (`add-on/ffmpeg/build/FFMPEG_TAG`) using
`add-on/ffmpeg/build/build-ffmpeg.sh` and `configure-flags.txt`:

- LGPL 2.1+ only (no GPL, no nonfree components).
- No encoders, no network/TLS protocols, and `--disable-autodetect` so binaries
  stay small and have no unexpected external runtime library dependencies.
- All HTTP downloading, retries, TLS, headers, `Range` resume, and AES-128
  decryption happen in AnymeX's Dart engine.
- This binary handles local lossless remuxing (MKV/MP4/WebM/TS), HLS/DASH
  segment merging, multi-audio and subtitle track muxing, chapter metadata
  embedding, and duration/stream probing.

## Regenerating manifests

```bash
python3 tools/gen_manifest.py
```

Each platform entry is only listed once its binary exists under
`add-on/ffmpeg/bin/<platform>/`.
