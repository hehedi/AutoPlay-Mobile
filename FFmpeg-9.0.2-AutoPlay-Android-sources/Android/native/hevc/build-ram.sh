#!/usr/bin/env bash
set -euo pipefail
repo="$1"
work="$repo/artifacts/android/hevc-native"
scratch="${HEVC_RAM_SCRATCH:-$work/ram-compile}"
native="$repo/Android/native/hevc"
archive="$repo/artifacts/cache/ffmpeg-9.0.2.tar.xz"
expected=8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e
mkdir -p "$scratch"
if mountpoint -q "$scratch"; then
    echo "Existing HEVC RAM compile mount must be retired before starting" >&2
    exit 2
fi
mount -t tmpfs -o size=3G,mode=0755,nosuid,nodev,exec tmpfs "$scratch"
retire() {
    for abi in x64 arm64; do
        local config="$scratch/$abi/linux-build/ffbuild/config.log"
        if [[ -f "$config" ]]; then cp "$config" "$work/$abi/config.ram.log"; fi
    done
    umount -- "$scratch" || true
}
trap retire EXIT

setup() {
    printf '%s  %s\n' "$expected" "$archive" | sha256sum --check --status
    tar -xf "$archive" -C "$scratch"
    local ndk="$repo/artifacts/android/toolchain/android-ndk-r30-windows.zip"
    printf '%s  %s\n' 9bf167a1985fa7d4a036186b78f702eab9179408 "$ndk" | sha1sum --check --status
    python3 "$native/extract-ndk-sysroot.py" "$ndk" "$scratch/ndk"
    mkdir -p "$scratch/llvm-linux"
    cp -a "$work/llvm-linux/toolchain" "$scratch/llvm-linux/toolchain"
}
export -f setup
export expected archive scratch native repo work
timeout -k 2s 108s bash -c setup 2>&1 | tee "$work/ram-setup.log"

build_target() {
    abi="$1"
    for step in Configure Avutil Swresample Avcodec Swscale Avformat Bridge; do
        local budget=120s
        if [[ "$step" == "Avcodec" ]]; then budget=360s; fi
        HEVC_BUILD_ROOT="$scratch" HEVC_ANDROID_SDK="$scratch/ndk" \
            timeout -k 2s "$budget" bash "$native/build-ffmpeg-linux.sh" "$repo" "$abi" "$step" 2>&1 |
                tee "$work/$abi/$step.ram.log"
    done
    for lib in avcodec avutil swscale swresample avformat autoplay_hevc; do
        cp "$scratch/$abi/lib$lib.so" "$work/$abi/lib$lib.so"
    done
    cp "$scratch/$abi/linux-build/config.h" "$work/$abi/config.h"
    cp "$scratch/$abi/linux-build/config_components.h" "$work/$abi/config_components.h"
    cp "$scratch/$abi/linux-build/ffbuild/config.mak" "$work/$abi/config.mak"
    cp "$scratch/$abi/linux-build/ffbuild/config.log" "$work/$abi/config.log"
}
build_target x64
build_target arm64
