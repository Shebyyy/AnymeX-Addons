#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 1 ]]; then
  echo "Usage: $0 <platform> [output-dir]"
  echo "Platforms: android-arm64-v8a android-armeabi-v7a android-x86_64 linux-x64 macos-arm64 macos-x64 windows-x64"
  exit 1
fi

TARGET="$1"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
OUT_DIR="${2:-${REPO_ROOT}/add-on/ffmpeg/bin/${TARGET}}"
FFMPEG_TAG="$(tr -d '[:space:]' < "${SCRIPT_DIR}/FFMPEG_TAG")"
WORK_DIR="${WORK_DIR:-${TMPDIR:-/tmp}/anymex-ffmpeg-build}"
SRC_DIR="${WORK_DIR}/FFmpeg-${FFMPEG_TAG}"
BUILD_DIR="${WORK_DIR}/out-${TARGET}"
JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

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

# Read base LGPL remux-only flags (bash 3.2 compatible for macOS)
BASE_FLAGS=()
while IFS= read -r line || [[ -n "${line}" ]]; do
  line="${line#"${line%%[![:space:]]*}"}"
  line="${line%"${line##*[![:space:]]}"}"
  if [[ -n "${line}" && "${line}" != \#* ]]; then
    BASE_FLAGS+=("${line}")
  fi
done < "${SCRIPT_DIR}/configure-flags.txt"

BIN_NAME="ffmpeg"
EXTRA_FLAGS=()
STRIP_TOOL=""

detect_ndk() {
  local ndk="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${ANDROID_NDK:-}}}"
  if [[ -z "${ndk}" || ! -d "${ndk}" ]]; then
    echo "ERROR: ANDROID_NDK_HOME is not set or does not exist" >&2
    exit 1
  fi
  echo "${ndk}"
}

detect_ndk_host() {
  local ndk="$1"
  local os_name
  os_name="$(uname -s | tr '[:upper:]' '[:lower:]')"
  case "${os_name}" in
    linux) echo "${ndk}/toolchains/llvm/prebuilt/linux-x86_64" ;;
    darwin)
      if [[ -d "${ndk}/toolchains/llvm/prebuilt/darwin-x86_64" ]]; then
        echo "${ndk}/toolchains/llvm/prebuilt/darwin-x86_64"
      else
        echo "${ndk}/toolchains/llvm/prebuilt/darwin-arm64"
      fi
      ;;
    *)
      echo "ERROR: Unsupported host OS for Android NDK: ${os_name}" >&2
      exit 1
      ;;
  esac
}

case "${TARGET}" in
  android-arm64-v8a)
    NDK="$(detect_ndk)"
    TOOLCHAIN="$(detect_ndk_host "${NDK}")"
    API=24
    CC="${TOOLCHAIN}/bin/aarch64-linux-android${API}-clang"
    STRIP_TOOL="${TOOLCHAIN}/bin/llvm-strip"
    EXTRA_FLAGS=(
      --enable-cross-compile
      --target-os=android
      --arch=aarch64
      --cc="${CC}"
      --cxx="${TOOLCHAIN}/bin/aarch64-linux-android${API}-clang++"
      --ar="${TOOLCHAIN}/bin/llvm-ar"
      --nm="${TOOLCHAIN}/bin/llvm-nm"
      --ranlib="${TOOLCHAIN}/bin/llvm-ranlib"
      --strip="${STRIP_TOOL}"
      --sysroot="${TOOLCHAIN}/sysroot"
      --extra-cflags="-O2 -fPIE -fPIC"
      --extra-ldflags="-pie -Wl,-z,max-page-size=16384"
    )
    ;;
  android-armeabi-v7a)
    NDK="$(detect_ndk)"
    TOOLCHAIN="$(detect_ndk_host "${NDK}")"
    API=24
    CC="${TOOLCHAIN}/bin/armv7a-linux-androideabi${API}-clang"
    STRIP_TOOL="${TOOLCHAIN}/bin/llvm-strip"
    EXTRA_FLAGS=(
      --enable-cross-compile
      --target-os=android
      --arch=arm
      --cpu=armv7-a
      --enable-neon
      --cc="${CC}"
      --cxx="${TOOLCHAIN}/bin/armv7a-linux-androideabi${API}-clang++"
      --ar="${TOOLCHAIN}/bin/llvm-ar"
      --nm="${TOOLCHAIN}/bin/llvm-nm"
      --ranlib="${TOOLCHAIN}/bin/llvm-ranlib"
      --strip="${STRIP_TOOL}"
      --sysroot="${TOOLCHAIN}/sysroot"
      --extra-cflags="-O2 -march=armv7-a -mfloat-abi=softfp -mfpu=neon -fPIE -fPIC"
      --extra-ldflags="-pie -Wl,-z,max-page-size=16384"
    )
    ;;
  android-x86_64)
    NDK="$(detect_ndk)"
    TOOLCHAIN="$(detect_ndk_host "${NDK}")"
    API=24
    CC="${TOOLCHAIN}/bin/x86_64-linux-android${API}-clang"
    STRIP_TOOL="${TOOLCHAIN}/bin/llvm-strip"
    EXTRA_FLAGS=(
      --enable-cross-compile
      --target-os=android
      --arch=x86_64
      --cc="${CC}"
      --cxx="${TOOLCHAIN}/bin/x86_64-linux-android${API}-clang++"
      --ar="${TOOLCHAIN}/bin/llvm-ar"
      --nm="${TOOLCHAIN}/bin/llvm-nm"
      --ranlib="${TOOLCHAIN}/bin/llvm-ranlib"
      --strip="${STRIP_TOOL}"
      --sysroot="${TOOLCHAIN}/sysroot"
      --disable-asm
      --extra-cflags="-O2 -fPIE -fPIC"
      --extra-ldflags="-pie -Wl,-z,max-page-size=16384"
    )
    ;;
  linux-x64)
    STRIP_TOOL="strip"
    EXTRA_FLAGS=(
      --target-os=linux
      --arch=x86_64
      --disable-x86asm
      --extra-cflags="-O2"
      --extra-ldflags="-static-libgcc"
    )
    ;;
  macos-arm64)
    STRIP_TOOL="strip"
    EXTRA_FLAGS=(
      --enable-cross-compile
      --target-os=darwin
      --arch=arm64
      --cc="clang"
      --extra-cflags="-O2 -arch arm64 -mmacosx-version-min=11.0"
      --extra-ldflags="-arch arm64 -mmacosx-version-min=11.0"
      --disable-asm
    )
    ;;
  macos-x64)
    STRIP_TOOL="strip"
    EXTRA_FLAGS=(
      --enable-cross-compile
      --target-os=darwin
      --arch=x86_64
      --cc="clang"
      --extra-cflags="-O2 -arch x86_64 -mmacosx-version-min=11.0"
      --extra-ldflags="-arch x86_64 -mmacosx-version-min=11.0"
      --disable-x86asm
    )
    ;;
  windows-x64)
    BIN_NAME="ffmpeg.exe"
    STRIP_TOOL="x86_64-w64-mingw32-strip"
    EXTRA_FLAGS=(
      --enable-cross-compile
      --target-os=mingw32
      --arch=x86_64
      --cross-prefix="x86_64-w64-mingw32-"
      --disable-x86asm
      --extra-cflags="-O2"
      --extra-ldflags="-static -static-libgcc"
    )
    ;;
  *)
    echo "ERROR: Unknown target '${TARGET}'" >&2
    exit 1
    ;;
esac

rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}"

echo "==> Configuring FFmpeg (${TARGET})"
(
  cd "${BUILD_DIR}"
  "${SRC_DIR}/configure" \
    --prefix="${BUILD_DIR}/install" \
    "${BASE_FLAGS[@]}" \
    "${EXTRA_FLAGS[@]}" || {
      echo "=== ffbuild/config.log (tail) ===" >&2
      tail -n 60 ffbuild/config.log >&2 || true
      exit 1
    }
)

echo "==> Building FFmpeg (${TARGET}) with -j${JOBS}"
make -C "${BUILD_DIR}" -j"${JOBS}"

OUT_FILE="${OUT_DIR}/${BIN_NAME}"
cp "${BUILD_DIR}/${BIN_NAME}" "${OUT_FILE}"

if [[ -n "${STRIP_TOOL}" ]] && command -v "${STRIP_TOOL}" >/dev/null 2>&1; then
  echo "==> Stripping ${OUT_FILE} with ${STRIP_TOOL}"
  "${STRIP_TOOL}" "${OUT_FILE}" || true
fi

if [[ "${BIN_NAME}" != *.exe ]]; then
  chmod +x "${OUT_FILE}"
fi

echo "==> Built ${OUT_FILE}"
ls -lh "${OUT_FILE}"
if command -v sha256sum >/dev/null 2>&1; then
  sha256sum "${OUT_FILE}"
elif command -v shasum >/dev/null 2>&1; then
  shasum -a 256 "${OUT_FILE}"
fi
