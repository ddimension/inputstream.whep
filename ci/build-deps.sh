#!/bin/bash
# Static WHEP dependencies: OpenSSL + libdatachannel (+libjuice, libsrtp, usrsctp), pinned by version/sha256/commit.
# Usage: ci/build-deps.sh android-armv7|linux-x86_64
# Env:   WORK      work directory (default: ../work next to the repository)
#        NDK_ROOT  Android NDK (android-armv7 only), r28c = 28.2.13676358
# Output: $WORK/deps/<target>/{include,lib}  (cache this directory)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${WORK:-$(cd "$HERE/../.." && pwd)/work}
TARGET=${1:-android-armv7}
JOBS=${JOBS:-$(nproc)}
# one source of truth: the versions, URLs, hashes and the patch live in depends/common (used by Kodi's addon build too)
DEPS=$HERE/../depends/common
read -r _ OSSL_URL < "$DEPS/openssl/openssl.txt"
read -r OSSL_SHA256 _ < "$DEPS/openssl/openssl.sha256"
OSSL_VER=${OSSL_URL##*/openssl-}; OSSL_VER=${OSSL_VER%.tar.gz}
read -r _ DC_URL DC_TAG < "$DEPS/libdatachannel/libdatachannel.txt"
DC_COMMIT=af4d275e6a61ba3da7ed83dec8d2edb63f51a2bc   # the commit the tag must resolve to (v0.25.0)
PATCH=$DEPS/libdatachannel/0001-rtp-extension-srtp-profile.patch   # SRTP profile selection, rtcGetSrtpProfile, RTP extension/marker setters
SRC=$WORK/src-deps
OUT=$WORK/deps/$TARGET
BO=$WORK/build-openssl-$TARGET
BD=$WORK/build-libdatachannel-$TARGET
mkdir -p "$SRC" "$OUT"

if [ "$TARGET" = android-armv7 ]; then
  : "${NDK_ROOT:?NDK_ROOT must point to the Android NDK r28c}"
  BIN=$NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin
  "$HERE/gen-toolchain.sh" "$NDK_ROOT" "$WORK"
  TC=(-DCMAKE_TOOLCHAIN_FILE="$WORK/android-armv7-toolchain.cmake")
else
  TC=()
fi

# ---- sources
if [ ! -f "$SRC/openssl-$OSSL_VER.tar.gz" ]; then
  curl -fsSL -o "$SRC/openssl-$OSSL_VER.tar.gz" "$OSSL_URL"
fi
echo "$OSSL_SHA256  $SRC/openssl-$OSSL_VER.tar.gz" | sha256sum -c -
[ -d "$SRC/openssl-$OSSL_VER" ] || tar -C "$SRC" -xzf "$SRC/openssl-$OSSL_VER.tar.gz"
if [ ! -d "$SRC/libdatachannel" ]; then
  git clone --depth 1 -b $DC_TAG --recurse-submodules --shallow-submodules \
    "$DC_URL" "$SRC/libdatachannel"
fi
[ "$(git -C "$SRC/libdatachannel" rev-parse HEAD)" = "$DC_COMMIT" ] || { echo "libdatachannel $DC_TAG is not $DC_COMMIT" >&2; exit 1; }
git -C "$SRC/libdatachannel" checkout -q -- .
git -C "$SRC/libdatachannel" apply "$PATCH"
echo "== libdatachannel patch applied"

# ---- OpenSSL (static)
if [ -f "$OUT/lib/libcrypto.a" ] && [ -f "$OUT/lib/libssl.a" ]; then
  echo "== OpenSSL present, skipped"
else
  rm -rf "$BO" && mkdir -p "$BO" && cd "$BO"
  if [ "$TARGET" = android-armv7 ]; then
    export ANDROID_NDK_ROOT=$NDK_ROOT PATH="$BIN:$PATH"
    "$SRC/openssl-$OSSL_VER/Configure" android-arm -D__ANDROID_API__=24 no-shared no-tests no-docs no-module \
      --prefix="$OUT" --openssldir=/data/local/tmp/ssl --libdir=lib -fPIC
  else
    "$SRC/openssl-$OSSL_VER/Configure" linux-x86_64 no-shared no-tests no-docs no-module \
      --prefix="$OUT" --openssldir=/etc/ssl --libdir=lib -fPIC
  fi
  make -j"$JOBS" build_libs
  make install_dev
fi

# ---- libdatachannel (static)
rm -rf "$BD"
cmake -S "$SRC/libdatachannel" -B "$BD" -G "Unix Makefiles" "${TC[@]}" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$OUT" -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DBUILD_SHARED_LIBS=OFF \
  -DCMAKE_FIND_ROOT_PATH="$OUT" \
  -DOPENSSL_ROOT_DIR="$OUT" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DUSE_GNUTLS=OFF -DUSE_MBEDTLS=OFF -DUSE_NICE=OFF \
  -DNO_WEBSOCKET=ON -DNO_EXAMPLES=ON -DNO_TESTS=ON
cmake --build "$BD" -j"$JOBS"
cmake --install "$BD"
echo "== archives"; ls -l "$OUT"/lib/*.a
