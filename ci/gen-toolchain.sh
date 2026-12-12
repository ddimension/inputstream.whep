#!/bin/bash
# Usage: gen-toolchain.sh <NDK_ROOT> <WORK>  -> $WORK/android-armv7-toolchain.cmake
# Kodi's cmake/addons does not forward ANDROID_* vars to the addon sub-build -> wrapper toolchain file
set -euo pipefail
NDK=$1; WORK=$2
mkdir -p "$WORK"
cat > "$WORK/android-armv7-toolchain.cmake" <<TC
set(ANDROID_ABI armeabi-v7a)
set(ANDROID_PLATFORM android-24)
set(ANDROID_STL c++_shared)
set(OS android)  # makes Kodi AddonHelpers name the output lib<name>.so like on device
include($NDK/build/cmake/android.toolchain.cmake)
list(APPEND CMAKE_FIND_ROOT_PATH $WORK/build-addon/build/depends $WORK/deps/android-armv7)  # ci/build-deps.sh prefix
TC
