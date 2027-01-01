#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
OUT_DIR="${1:-${REPO_ROOT}/add-on/ffmpeg/ios}"
VERSION="$(tr -d '[:space:]' < "${SCRIPT_DIR}/VERSION")"
FFMPEG_TAG="$(tr -d '[:space:]' < "${SCRIPT_DIR}/FFMPEG_TAG")"
WORK_DIR="${WORK_DIR:-${TMPDIR:-/tmp}/anymex-ffmpeg-ios-build}"
SRC_DIR="${WORK_DIR}/FFmpeg-${FFMPEG_TAG}"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

mkdir -p "${WORK_DIR}" "${OUT_DIR}"

if [[ ! -d "${SRC_DIR}" ]]; then
  TARBALL="${WORK_DIR}/ffmpeg-${FFMPEG_TAG}.tar.gz"
  if [[ ! -f "${TARBALL}" ]]; then
    echo "==> Downloading FFmpeg ${FFMPEG_TAG}"
    curl -fSL "https://github.com/FFmpeg/FFmpeg/archive/refs/tags/${FFMPEG_TAG}.tar.gz" -o "${TARBALL}"
  fi
  echo "==> Extracting FFmpeg ${FFMPEG_TAG}"
  tar -xzf "${TARBALL}" -C "${WORK_DIR}"
fi

# Read base LGPL flags, swap CLI program build for library-only static build.
BASE_FLAGS=()
while IFS= read -r line || [[ -n "${line}" ]]; do
  line="${line#"${line%%[![:space:]]*}"}"
  line="${line%"${line##*[![:space:]]}"}"
  if [[ -z "${line}" || "${line}" == \#* ]]; then
    continue
  fi
  case "${line}" in
    --enable-ffmpeg|--enable-avfilter|--enable-swscale|--enable-swresample)
      continue
      ;;
    *)
      BASE_FLAGS+=("${line}")
      ;;
  esac
done < "${SCRIPT_DIR}/configure-flags.txt"

BASE_FLAGS+=(
  --disable-programs
  --disable-avfilter
  --disable-swscale
  --disable-swresample
  --enable-static
  --disable-shared
)

EXPORT_LIST="${WORK_DIR}/exports.txt"
cat > "${EXPORT_LIST}" <<'EOF'
_anymex_ffmpeg_cancel_create
_anymex_ffmpeg_cancel_trigger
_anymex_ffmpeg_cancel_destroy
_anymex_ffmpeg_probe_duration
_anymex_ffmpeg_remux_to_mkv
EOF

build_slice() {
  local slice_name="$1"
  local sdk="$2"
  local arch="$3"
  local min_flag="$4"

  local build_dir="${WORK_DIR}/out-${slice_name}"
  local fw_dir="${WORK_DIR}/fw-${slice_name}/AnymeXFFmpeg.framework"
  rm -rf "${build_dir}" "${WORK_DIR}/fw-${slice_name}"
  mkdir -p "${build_dir}" "${fw_dir}/Headers" "${fw_dir}/Modules"

  local sdk_path
  sdk_path="$(xcrun --sdk "${sdk}" --show-sdk-path)"
  local cc
  cc="$(xcrun --sdk "${sdk}" -f clang)"
  local ar
  ar="$(xcrun --sdk "${sdk}" -f ar)"
  local ranlib
  ranlib="$(xcrun --sdk "${sdk}" -f ranlib)"
  local strip_tool
  strip_tool="$(xcrun --sdk "${sdk}" -f strip)"

  local cflags="-O2 -arch ${arch} -isysroot ${sdk_path} ${min_flag} -fPIC -fvisibility=hidden"
  local ldflags="-arch ${arch} -isysroot ${sdk_path} ${min_flag}"

  echo "==> Configuring FFmpeg (${slice_name})"
  (
    cd "${build_dir}"
    "${SRC_DIR}/configure" \
      --prefix="${build_dir}/install" \
      "${BASE_FLAGS[@]}" \
      --enable-cross-compile \
      --target-os=darwin \
      --arch="${arch}" \
      --disable-asm \
      --cc="${cc}" \
      --ar="${ar}" \
      --ranlib="${ranlib}" \
      --strip="${strip_tool}" \
      --sysroot="${sdk_path}" \
      --extra-cflags="${cflags}" \
      --extra-ldflags="${ldflags}" || {
        echo "=== ffbuild/config.log (tail) ===" >&2
        tail -n 60 ffbuild/config.log >&2 || true
        exit 1
      }
  )

  echo "==> Building FFmpeg static libs (${slice_name}) with -j${JOBS}"
  make -C "${build_dir}" -j"${JOBS}"

  echo "==> Compiling remux_bridge.c (${slice_name})"
  "${cc}" ${cflags} -Wall -Wextra -Werror \
    -I"${SCRIPT_DIR}" \
    -I"${SRC_DIR}" \
    -I"${build_dir}" \
    -c "${SCRIPT_DIR}/remux_bridge.c" \
    -o "${build_dir}/remux_bridge.o"

  echo "==> Linking AnymeXFFmpeg.framework (${slice_name})"
  "${cc}" \
    -dynamiclib \
    -arch "${arch}" \
    -isysroot "${sdk_path}" \
    "${min_flag}" \
    -install_name "@rpath/AnymeXFFmpeg.framework/AnymeXFFmpeg" \
    -Wl,-exported_symbols_list,"${EXPORT_LIST}" \
    -Wl,-dead_strip \
    -o "${fw_dir}/AnymeXFFmpeg" \
    "${build_dir}/remux_bridge.o" \
    "${build_dir}/libavformat/libavformat.a" \
    "${build_dir}/libavcodec/libavcodec.a" \
    "${build_dir}/libavutil/libavutil.a" \
    -lm -lpthread

  "${strip_tool}" -x "${fw_dir}/AnymeXFFmpeg"

  echo "==> Exported symbols (${slice_name}):"
  xcrun nm -gU "${fw_dir}/AnymeXFFmpeg"

  cp "${SCRIPT_DIR}/remux_bridge.h" "${fw_dir}/Headers/remux_bridge.h"

  cat > "${fw_dir}/Modules/module.modulemap" <<'EOF'
framework module AnymeXFFmpeg {
  umbrella header "remux_bridge.h"
  export *
  module * { export * }
}
EOF

  local platform_name="iPhoneOS"
  if [[ "${sdk}" == "iphonesimulator" ]]; then
    platform_name="iPhoneSimulator"
  fi

  cat > "${fw_dir}/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleExecutable</key>
  <string>AnymeXFFmpeg</string>
  <key>CFBundleIdentifier</key>
  <string>com.ryan.anymex.ffmpeg</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>AnymeXFFmpeg</string>
  <key>CFBundlePackageType</key>
  <string>FMWK</string>
  <key>CFBundleShortVersionString</key>
  <string>${VERSION}</string>
  <key>CFBundleVersion</key>
  <string>${VERSION}</string>
  <key>MinimumOSVersion</key>
  <string>15.0</string>
  <key>CFBundleSupportedPlatforms</key>
  <array>
    <string>${platform_name}</string>
  </array>
</dict>
</plist>
EOF
}

build_slice "ios-arm64" "iphoneos" "arm64" "-mios-version-min=15.0"
build_slice "ios-arm64-simulator" "iphonesimulator" "arm64" "-mios-simulator-version-min=15.0"

XCFRAMEWORK_PATH="${WORK_DIR}/AnymeXFFmpeg.xcframework"
rm -rf "${XCFRAMEWORK_PATH}"

echo "==> Creating AnymeXFFmpeg.xcframework"
xcodebuild -create-xcframework \
  -framework "${WORK_DIR}/fw-ios-arm64/AnymeXFFmpeg.framework" \
  -framework "${WORK_DIR}/fw-ios-arm64-simulator/AnymeXFFmpeg.framework" \
  -output "${XCFRAMEWORK_PATH}"

ARCHIVE_NAME="AnymeXFFmpeg.xcframework.tar.gz"
ARCHIVE_PATH="${OUT_DIR}/${ARCHIVE_NAME}"
tar -czf "${ARCHIVE_PATH}" -C "${WORK_DIR}" "AnymeXFFmpeg.xcframework"

SHA256="$(shasum -a 256 "${ARCHIVE_PATH}" | awk '{print $1}')"
SIZE="$(wc -c < "${ARCHIVE_PATH}" | tr -d '[:space:]')"

cat > "${OUT_DIR}/manifest.json" <<EOF
{
  "schema": 1,
  "id": "ffmpeg-ios",
  "version": "${VERSION}",
  "ffmpeg_tag": "${FFMPEG_TAG}",
  "notes": "FFmpeg ${FFMPEG_TAG}, LGPL 2.1+, dynamic XCFramework with private static libs (exports only anymex_ffmpeg_* symbols to avoid clashes with libmpv)",
  "archive": "${ARCHIVE_NAME}",
  "sha256": "${SHA256}",
  "size": ${SIZE},
  "slices": [
    "ios-arm64",
    "ios-arm64-simulator"
  ]
}
EOF

echo "==> Built ${ARCHIVE_PATH}"
ls -lh "${ARCHIVE_PATH}"
cat "${OUT_DIR}/manifest.json"
