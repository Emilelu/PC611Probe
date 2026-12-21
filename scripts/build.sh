#!/bin/bash
# Build:
#   PC611Probe.kext        macOS 12+ (Darwin 21+), Lilu plugin + runtime route
#   PC611ProbeLegacy.kext  macOS 11 Big Sur (Darwin 20), standalone (no Lilu)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${SDK:-$(xcrun --sdk macosx --show-sdk-path)}"
KERNEL_HEADERS="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
LILU="$ROOT/Vendor/Lilu"
BUILD="$ROOT/build"
VERSION="${VERSION:-1.2.2}"

mkdir -p "$BUILD/include/IOKit/pci" "$BUILD/obj"

# The macOS 26 CLT SDK's IOPCIDevice.h includes PCIDriverKit's IOPCIDevice.h
# when it is available, which collides with the kernel header.  Use a copy
# with that opt-out forced off.
if grep -q "TARGET_OS_HAS_PCIDRIVERKIT_IOPCIDEVICE" \
    "$KERNEL_HEADERS/IOKit/pci/IOPCIDevice.h" 2>/dev/null; then
  sed 's/#define TARGET_OS_HAS_PCIDRIVERKIT_IOPCIDEVICE __has_include(<PCIDriverKit\/IOPCIDevice.h>)/#define TARGET_OS_HAS_PCIDRIVERKIT_IOPCIDEVICE 0/' \
    "$KERNEL_HEADERS/IOKit/pci/IOPCIDevice.h" \
    > "$BUILD/include/IOKit/pci/IOPCIDevice.h"
fi

COMMON_CXX=(-arch x86_64 -std=c++14 -fapple-kext -fno-builtin
  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables
  -DKERNEL -DKERNEL_PRIVATE -D__KERNEL__
  -Wno-deprecated-declarations -Wno-inconsistent-missing-override \
  -D__ACIDANTHERA_MAC_SDK=1)
COMMON_C=(-arch x86_64 -fno-builtin
  -DKERNEL -DKERNEL_PRIVATE -D__KERNEL__)

# 1. Lilu plugin bootstrap object (provides PRODUCT_NAME_kern_start/stop).
xcrun clang++ "${COMMON_CXX[@]}" \
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS" \
  -isystem "$LILU" \
  -DPRODUCT_NAME=PC611Probe -DMODULE_VERSION="$VERSION" \
  -c "$LILU/Library/plugin_start.cpp" -o "$BUILD/obj/plugin_start.o"

# 2. Modern kext (Darwin 21+, Lilu route fallback).
MODERN="$BUILD/PC611Probe.kext"
mkdir -p "$MODERN/Contents/MacOS" "$BUILD/obj/modern"
cp "$ROOT/Info/PC611Probe-Info.plist" "$MODERN/Contents/Info.plist"
xcrun clang++ "${COMMON_CXX[@]}" \
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS" \
  -isystem "$LILU" \
  -DPRODUCT_NAME=PC611Probe -DMODULE_VERSION="$VERSION" -DPC611_BIGSUR_BUILD=0 \
  -c "$ROOT/src/PC611Probe.cpp" -o "$BUILD/obj/modern/PC611Probe.o"
xcrun clang "${COMMON_C[@]}" \
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS" \
  -DMODULE_VERSION="$VERSION" \
  -c "$ROOT/src/KmodInfo.c" -o "$BUILD/obj/modern/KmodInfo.o"
xcrun clang++ -arch x86_64 -nostdlib -static -Wl,-kext \
  -o "$MODERN/Contents/MacOS/PC611Probe" \
  "$BUILD/obj/modern/PC611Probe.o" \
  "$BUILD/obj/plugin_start.o" \
  "$BUILD/obj/modern/KmodInfo.o" \
  "$SDK/usr/lib/libkmod.a"
codesign --force --sign - "$MODERN"
echo "Built $MODERN"

# 3. Big Sur kext (Darwin 20, standalone).
LEGACY="$BUILD/PC611ProbeLegacy.kext"
mkdir -p "$LEGACY/Contents/MacOS" "$BUILD/obj/legacy"
cp "$ROOT/Info/PC611ProbeLegacy-Info.plist" "$LEGACY/Contents/Info.plist"
xcrun clang++ "${COMMON_CXX[@]}" \
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS" \
  -DMODULE_VERSION="$VERSION" -DPC611_BIGSUR_BUILD=1 \
  -c "$ROOT/src/PC611Probe.cpp" -o "$BUILD/obj/legacy/PC611Probe.o"
xcrun clang "${COMMON_C[@]}" \
  -isysroot "$SDK" -I"$BUILD/include" -I"$KERNEL_HEADERS" \
  -DMODULE_VERSION="$VERSION" \
  -c "$ROOT/src/KmodInfoLegacy.c" -o "$BUILD/obj/legacy/KmodInfo.o"
xcrun clang++ -arch x86_64 -nostdlib -static -Wl,-kext \
  -o "$LEGACY/Contents/MacOS/PC611ProbeLegacy" \
  "$BUILD/obj/legacy/PC611Probe.o" \
  "$BUILD/obj/legacy/KmodInfo.o" \
  "$SDK/usr/lib/libkmod.a"
codesign --force --sign - "$LEGACY"
echo "Built $LEGACY"
