#!/bin/sh
# Builds vendor/lib/libblood_rtc.a: Google's libwebrtc behind the C functions of
# blood_rtc.h. Needs Linux x86-64 or arm64, curl, unzip and Clang 20 or newer.
#
# libwebrtc itself is a prebuilt archive from LiveKit, pinned by SHA-256. It is the
# version Rusty Teams uses (vendor/webrtc-sys-build). It brings its own C++ library,
# which is why everything ends up in one archive that shows C functions only.
set -eu

tag=webrtc-89d790b
here=$(cd "$(dirname "$0")" && pwd)
cache=${BLOOD_RTC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/blood-webrtc}

case "$(uname -sm)" in
  "Linux x86_64")
    triple=linux-x64-release
    sha=b167adad5291cea0e4d66a0454d9d52d2ad714e6b0ed70f4410317d3ebde70c5 ;;
  "Linux aarch64")
    triple=linux-arm64-release
    sha=f716b10eade18dd11b03b9f93b50cee2ca2eec73b975a63f2ae9ea2a35706420 ;;
  *) echo "build.sh: only Linux x86-64 and arm64 are supported so far" >&2; exit 1 ;;
esac

cxx=${CXX:-}
if [ -z "$cxx" ]; then
  for c in clang++-23 clang++-22 clang++-21 clang++-20 clang++; do
    if command -v "$c" >/dev/null 2>&1; then cxx=$c; break; fi
  done
fi
major=$("${cxx:-false}" -dumpversion 2>/dev/null | cut -d. -f1) || major=0
if [ "${major:-0}" -lt 20 ]; then
  echo "build.sh: needs Clang 20 or newer (on Ubuntu 24.04: apt install clang-20 lld-20 llvm-20)" >&2
  exit 1
fi
cc=$(echo "$cxx" | sed 's/clang++/clang/')
tool() {
  p=$("$cxx" -print-prog-name="$1")
  command -v "$p" || { echo "build.sh: $1 is missing" >&2; exit 1; }
}
lld=$(tool ld.lld)
objcopy=$(tool llvm-objcopy)
ar=$(tool llvm-ar)

root=$cache/$tag/$triple
if [ ! -f "$root/.verified" ]; then
  mkdir -p "$cache/$tag"
  tmp=$(mktemp -d "$cache/$tag/tmp.XXXXXX")
  trap 'rm -rf "$tmp"' EXIT
  echo "downloading libwebrtc ($triple, about 150 MB)"
  curl -fsSL --retry 3 -o "$tmp/webrtc.zip" \
    "https://github.com/livekit/rust-sdks/releases/download/$tag/webrtc-$triple.zip"
  echo "$sha  $tmp/webrtc.zip" | sha256sum -c - >/dev/null
  unzip -q "$tmp/webrtc.zip" -d "$tmp"
  touch "$tmp/$triple/.verified"
  rm -rf "$root"
  mv "$tmp/$triple" "$root"
fi

inc=$root/include
obj=$(mktemp -d)
trap 'rm -rf "$obj" ${tmp:+"$tmp"}' EXIT

# The defines libwebrtc was built with: a different set would mean different
# struct layouts. The compiler revision is a quoted string nobody reads.
defines=$(sed -n 's/^defines = //p' "$root/webrtc.ninja" | sed 's/-DCR_CLANG_REVISION=[^ ]*//')

# shellcheck disable=SC2086 # $defines is a list of flags
"$cxx" -std=c++20 -O2 -fPIC -fvisibility=hidden -fvisibility-inlines-hidden \
  -ffunction-sections -fdata-sections $defines -Wall -Wextra -nostdinc++ \
  -isystem "$inc/third_party/libc++/src/include" \
  -isystem "$inc/third_party/libc++abi/src/include" \
  -isystem "$inc/buildtools/third_party/libc++" \
  -isystem "$inc" -isystem "$inc/third_party/abseil-cpp" -isystem "$inc/third_party/libyuv/include" \
  -Wno-#warnings -c "$here/blood_rtc.cc" -o "$obj/blood_rtc.o"
"$cc" -std=c11 -O2 -fPIC -Wall -Wextra -c "$here/x11_stubs.c" -o "$obj/x11_stubs.o"

# One object with every C++ symbol made local, so that libwebrtc's own copies of libc++,
# BoringSSL and libvpx cannot collide with another library in the same program.
"$lld" -r --gc-sections --force-group-allocation --strip-debug \
  $(sed -n 's/.*"\(blood_rtc_[a-z_]*\)".*/-u \1/p' "$here/../package.blood") \
  "$obj/blood_rtc.o" "$obj/x11_stubs.o" "$root/lib/libwebrtc.a" -o "$obj/all.o"
"$objcopy" --wildcard --keep-global-symbol='blood_rtc_*' --remove-section=.llvm_addrsig "$obj/all.o"

# Archived elsewhere first: `ar` would add to an archive that is already there.
"$ar" rcs "$obj/libblood_rtc.a" "$obj/all.o"
out=$here/../vendor/lib
mkdir -p "$out"
mv -f "$obj/libblood_rtc.a" "$out/libblood_rtc.a"
cp "$root/LICENSE.md" "$out/LIBWEBRTC-LICENSE.md"
ls -l "$out/libblood_rtc.a"
