#!/bin/bash
# Build the addon for Android armeabi-v7a (API 24) or the host with Kodi's cmake/addons, exactly like the local scripts.
# Usage: ci/build-addon.sh <addon-id> android-armv7|linux-x86_64
# Env:   WORK (default ../work), XBMC (Kodi checkout, default $WORK/xbmc), NDK_ROOT (android),
#        ADDON_VERSION_PREFIX (prepended to the packaged addon version, e.g. "23." for the Kodi 23 builds of branch Q)
# Needs deps from ci/build-deps.sh in $WORK/deps/<target>.
# Output: $WORK/dist/<addon-id>-<version>-<target>.zip (stripped)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
WORK=${WORK:-$(cd "$REPO/.." && pwd)/work}
ADDON=${1:?addon id}
TARGET=${2:-android-armv7}
XBMC=${XBMC:-$WORK/xbmc}
JOBS=${JOBS:-$(nproc)}
BUILD=$WORK/build-addon
INSTALL=$WORK/install
DEFS=$WORK/addon-defs
SRCS=$WORK/addon-src
DIST=$WORK/dist

# Kodi's cmake/addons expects the checkout in <prefix>/<addon-id>
mkdir -p "$SRCS" "$DEFS/$ADDON"
# Our CI builds OpenSSL/libdatachannel itself (ci/build-deps.sh, WHEP_DEPS_PREFIX), so the depends/ directory, which
# makes Kodi's addon build compile them a second time, is left out of the source view; the git directory too.
rm -rf "$SRCS/$ADDON"; mkdir -p "$SRCS/$ADDON"
for e in "$REPO"/* "$REPO"/.[!.]*; do
  case "$(basename "$e")" in depends|.git) continue ;; esac
  ln -s "$e" "$SRCS/$ADDON/"
done
echo "$ADDON file://$SRCS/$ADDON" > "$DEFS/$ADDON/$ADDON.txt"
if [ "$TARGET" = android-armv7 ]; then
  : "${NDK_ROOT:?}"
  echo "android" > "$DEFS/$ADDON/platforms.txt"
  "$HERE/gen-toolchain.sh" "$NDK_ROOT" "$WORK"
  PLAT=(-DCMAKE_TOOLCHAIN_FILE="$WORK/android-armv7-toolchain.cmake" -DCORE_SYSTEM_NAME=android -DCORE_PLATFORM_NAME=android -DCPU=armeabi-v7a)
  STRIP=$NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
else
  PLAT=()
  STRIP=strip
fi
export WHEP_DEPS_PREFIX=$WORK/deps/$TARGET
# ';'-separated CMAKE_PREFIX_PATH is split by ExternalProject -> let find_package(Kodi) find KodiConfig via the env var
export CMAKE_PREFIX_PATH=$BUILD/build/depends

cmake -S "$XBMC/cmake/addons" -B "$BUILD" -G "Unix Makefiles" \
  -DADDONS_TO_BUILD="$ADDON" \
  -DADDONS_DEFINITION_DIR="$DEFS" \
  -DADDON_SRC_PREFIX="$SRCS" \
  -DCMAKE_BUILD_TYPE=Release \
  "${PLAT[@]}" \
  -DCMAKE_INSTALL_PREFIX="$INSTALL" -DPACKAGE_ZIP=1
cmake --build "$BUILD" -j"$JOBS"
echo "== build done"
# the host build is only a compile check (the library has no lib prefix there, nothing is packaged)
[ "$TARGET" = android-armv7 ] || exit 0

rm -rf "$DIST"; mkdir -p "$DIST"
cp -a "$INSTALL/$ADDON" "$DIST/$ADDON"
"$STRIP" --strip-unneeded "$DIST/$ADDON/"lib*.so
VER=$(sed -n 's/^  version="\(.*\)"$/\1/p' "$DIST/$ADDON/addon.xml" | head -1)
[ -n "$VER" ] || { echo "no version in addon.xml" >&2; exit 1; }
if [ -n "${ADDON_VERSION_PREFIX:-}" ]; then
  sed -i "0,/^  version=\"$VER\"\$/s//  version=\"$ADDON_VERSION_PREFIX$VER\"/" "$DIST/$ADDON/addon.xml"
  VER=$ADDON_VERSION_PREFIX$VER
  grep -q "^  version=\"$VER\"\$" "$DIST/$ADDON/addon.xml" || { echo "version prefix failed" >&2; exit 1; }
fi
(cd "$DIST" && zip -qr "$ADDON-$VER-$TARGET.zip" "$ADDON")
ls -l "$DIST"/*.zip "$DIST/$ADDON/"lib*.so
echo "ADDON_VERSION=$VER" > "$DIST/version.env"
