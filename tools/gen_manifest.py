#!/usr/bin/env python3
"""Regenerates add-on/<id>/manifest.json and addons.json from binaries under
add-on/<id>/bin/<platform>/. Safe to run locally or in CI. A platform is only
listed in the manifest when its binary is present."""
import hashlib
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

META = {
    "ffmpeg": {
        "name": "FFmpeg Media Engine",
        "description": "Lossless remuxing (MKV/MP4), HLS/DASH merging, multi-audio/subtitles, and chapter embedding for downloads.",
        "binary": "ffmpeg",
    },
}


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    index = {"schema": 1, "addons": []}
    for addon_id, meta in META.items():
        addon_dir = os.path.join(ROOT, "add-on", addon_id)
        build_dir = os.path.join(addon_dir, "build")
        version = open(os.path.join(build_dir, "VERSION"), encoding="utf-8").read().strip()
        ffmpeg_tag = open(os.path.join(build_dir, "FFMPEG_TAG"), encoding="utf-8").read().strip()

        files = {}
        bin_dir = os.path.join(addon_dir, "bin")
        if os.path.isdir(bin_dir):
            for platform in sorted(os.listdir(bin_dir)):
                platform_dir = os.path.join(bin_dir, platform)
                if not os.path.isdir(platform_dir):
                    continue
                for name in (meta["binary"], meta["binary"] + ".exe"):
                    bin_path = os.path.join(platform_dir, name)
                    if os.path.isfile(bin_path):
                        files[platform] = {
                            "path": f"bin/{platform}/{name}",
                            "sha256": sha256(bin_path),
                            "size": os.path.getsize(bin_path),
                            "executable": True,
                        }
                        break

        manifest = {
            "schema": 1,
            "id": addon_id,
            "version": version,
            "notes": f"FFmpeg {ffmpeg_tag}, LGPL 2.1+, local remux and probe only",
            "files": files,
        }
        with open(os.path.join(addon_dir, "manifest.json"), "w", encoding="utf-8") as f:
            json.dump(manifest, f, indent=2)
            f.write("\n")

        index["addons"].append({
            "id": addon_id,
            "name": meta["name"],
            "description": meta["description"],
            "version": version,
            "path": f"add-on/{addon_id}",
            "manifest": f"add-on/{addon_id}/manifest.json",
            "platforms": sorted(files),
        })

    with open(os.path.join(ROOT, "addons.json"), "w", encoding="utf-8") as f:
        json.dump(index, f, indent=2)
        f.write("\n")

    print(json.dumps(index, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
