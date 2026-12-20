#!/bin/bash
# Build PC611Probe.kext (macOS 12+ / Darwin 21+) and
# PC611ProbeLegacy.kext (macOS 11 Big Sur / Darwin 20).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${SDK:-$(xcrun --sdk macosx --show-sdk-path)}"
KERNEL_HEADERS="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
BUILD="$ROOT/build"
VERSION="${VERSION:-1.1.0}"

mkdir -p "$BUILD/include/IOKit/pci" "$BUILD/obj"

# The macOS 26 CLT SDK's IOPCIDevice.h includes PCIDriverKit's IOPCIDevice.h
# when it is available, which collides with the kernel header.  Check out a
# copy of the header with that opt-out forced off.
if grep -q "TARGET_OS_HAS_PCIDRIVERKIT_IOPCIDEVICE" \
    "$KERNEL_HEADERS/IOKit/pci/IOPCIDevice.h" 2>/dev/null; then
  sed 's/#define TARGET_OS_HAS_PCIDRIVERKIT_IOPCIDEVICE __has_include(<PCIDriverKit\/IOPCIDevice.h>)/#define TARGET_OS_HAS_PCIDRIVERKIT_IOPCIDEVICE 0/' \
    "$KERNEL_HEADERS/IOKit/pci/IOPCIDevice.h" \
    > "$BUILD/include/IOKit/pci/IOPCIDevice.h"
fi

CLANGXX=(xcrun clang++ -arch x86_64 -std=c++14 -fapple-kext -fno-builtin
  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables
  -DKERNEL -DKERNEL_PRIVATE -D__KERNEL__
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS"
  -Wno-deprecated-declarations -Wno-inconsistent-missing-override)
CLANG=(xcrun clang -arch x86_64 -fno-builtin
  -DKERNEL -DKERNEL_PRIVATE -D__KERNEL__
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS")

build_kext() {
  local name="$1"
  local definition="$2"
  local kmod_src="$3"
  local info_plist="$4"

  local kext="$BUILD/$name.kext"
  local obj="$BUILD/obj/$name"
  mkdir -p "$kext/Contents/MacOS" "$obj"

  cp "$info_plist" "$kext/Contents/Info.plist"

  "${CLANGXX[@]}" $definition -c "$ROOT/src/PC611Probe.cpp" \
    -o "$obj/PC611Probe.o"
  "${CLANG[@]}" -DMODULE_VERSION="$VERSION" -c "$kmod_src" \
    -o "$obj/KmodInfo.o"
  xcrun clang++ -arch x86_64 -nostdlib -static -Wl,-kext \
    -o "$kext/Contents/MacOS/$name" \
    "$obj/PC611Probe.o" "$obj/KmodInfo.o" \
    "$SDK/usr/lib/libkmod.a"
  codesign --force --sign - "$kext"
  echo "Built $kext"
}

build_kext PC611Probe "-DPC611_BIGSUR_BUILD=0" \
  "$ROOT/src/KmodInfo.c" "$ROOT/Info/PC611Probe-Info.plist"
build_kext PC611ProbeLegacy "-DPC611_BIGSUR_BUILD=1" \
  "$ROOT/src/KmodInfoLegacy.c" "$ROOT/Info/PC611ProbeLegacy-Info.plist"
