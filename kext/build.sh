#!/bin/sh
# Builds build/kext/Mbox3FW.kext (x86_64 only, unsigned apart from an ad-hoc signature). Run on a Mac with Xcode or the
# command line tools. Checks the result with kmutil (dependencies against the running system's kexts).
set -eu
cd "$(dirname "$0")/.."
SDK=$(xcrun --show-sdk-path)
K="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
VER=$(cat VERSION)
OUT=build/kext/Mbox3FW.kext
rm -rf build/kext; mkdir -p "$OUT/Contents/MacOS"
xcrun clang++ -arch x86_64 -mmacosx-version-min=12.0 -std=gnu++17 -O2 -g \
  -mkernel -fapple-kext -nostdlib -nostdinc -fno-rtti -fno-exceptions -fno-builtin \
  -DKERNEL -DKERNEL_PRIVATE=0 -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -isystem "$K" -I "$K/IOKit/firewire" \
  -Wall -Wno-deprecated-declarations -Wno-inconsistent-missing-override \
  -c kext/Mbox3FW.cpp -o build/kext/Mbox3FW.o
# kmod_info: names the start/stop routines
cat > build/kext/kmod_info.c <<C
#include <mach/mach_types.h>
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
extern kern_return_t Mbox3FW_start(kmod_info_t *, void *);
extern kern_return_t Mbox3FW_stop(kmod_info_t *, void *);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.mbox3pro.driver.Mbox3FW, "$VER", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = Mbox3FW_start;
__private_extern__ kmod_stop_func_t *_antimain = Mbox3FW_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
C
xcrun clang -arch x86_64 -mmacosx-version-min=12.0 -mkernel -nostdlib -nostdinc -DKERNEL -isystem "$K" \
  -c build/kext/kmod_info.c -o build/kext/kmod_info.o
xcrun clang++ -arch x86_64 -mmacosx-version-min=12.0 -mkernel -nostdlib -fapple-kext \
  -Xlinker -kext -Xlinker -export_dynamic \
  build/kext/Mbox3FW.o build/kext/kmod_info.o -lkmodc++ -lkmod -lcc_kext \
  -o "$OUT/Contents/MacOS/Mbox3FW"
BV=$(echo "$VER" | sed 's/-.*//')
sed -e "s/@VERSION@/$VER/" -e "s/@BUNDLEVERSION@/$BV/" kext/Info.plist > "$OUT/Contents/Info.plist"
codesign -s - -f "$OUT"
file "$OUT/Contents/MacOS/Mbox3FW"
nm -u "$OUT/Contents/MacOS/Mbox3FW" | head -40
echo "--- kmutil libraries (what the kext links against on this system)"
kmutil libraries -p "$OUT" 2>&1 || true
echo "--- kextlibs"
kextlibs -xml "$OUT" 2>&1 || true
echo "--- kmutil print-diagnostics"
kmutil print-diagnostics -p "$OUT" 2>&1 || true
