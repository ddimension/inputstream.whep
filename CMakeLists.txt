cmake_minimum_required(VERSION 3.5...4.0)
project(inputstream.whep)

find_package(Kodi REQUIRED)

set(CMAKE_CXX_STANDARD 17)

# Static dependencies (OpenSSL, libdatachannel with libjuice/libsrtp/usrsctp), include/ and lib/ below one prefix:
#  - Kodi's addon build system (cmake/addons) builds them from depends/common into ADDON_DEPENDS_PATH, which is part of
#    CMAKE_PREFIX_PATH (default here)
#  - our own CI (ci/build-deps.sh) and the local scripts pass the prefix explicitly through WHEP_DEPS_PREFIX
if(DEFINED ENV{WHEP_DEPS_PREFIX})
  set(WHEP_DEPS_PREFIX "$ENV{WHEP_DEPS_PREFIX}")
elseif(NOT WHEP_DEPS_PREFIX)
  find_library(WHEP_DATACHANNEL_LIB NAMES datachannel PATH_SUFFIXES lib NO_CACHE)
  if(WHEP_DATACHANNEL_LIB)
    get_filename_component(_whep_libdir "${WHEP_DATACHANNEL_LIB}" DIRECTORY)
    get_filename_component(WHEP_DEPS_PREFIX "${_whep_libdir}/.." ABSOLUTE)
  else()
    set(WHEP_DEPS_PREFIX "${PROJECT_SOURCE_DIR}/../deps/android-armv7")
  endif()
endif()
foreach(_lib datachannel juice srtp2 usrsctp ssl crypto)
  if(NOT EXISTS "${WHEP_DEPS_PREFIX}/lib/lib${_lib}.a")
    message(FATAL_ERROR "WHEP dependency lib${_lib}.a not found in ${WHEP_DEPS_PREFIX}/lib (depends/common via Kodi's addon build, or ci/build-deps.sh)")
  endif()
endforeach()

# the shared WHEP client library lives in lib/whep-client (override with -DWHEP_COMMON_DIR=<dir with a CMakeLists
# defining the target whep-client>, e.g. a checkout of this repository as a submodule of pvr.hts)
if(NOT WHEP_COMMON_DIR)
  set(WHEP_COMMON_DIR "${PROJECT_SOURCE_DIR}/lib/whep-client")
endif()
include_directories(${KODI_INCLUDE_DIR}/.. ${WHEP_DEPS_PREFIX}/include ${PROJECT_SOURCE_DIR}/src)
add_compile_options(-fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections)

set(WHEP_SOURCES src/addon.cpp
                 src/WhepInputStream.cpp
                 src/WhepInputStream.h
                 src/WhepSession.cpp
                 src/WhepSession.h)

add_subdirectory(${WHEP_COMMON_DIR} whep-client)

set(DEPLIBS whep-client
            ${WHEP_DEPS_PREFIX}/lib/libdatachannel.a
            ${WHEP_DEPS_PREFIX}/lib/libjuice.a
            ${WHEP_DEPS_PREFIX}/lib/libsrtp2.a
            ${WHEP_DEPS_PREFIX}/lib/libusrsctp.a
            ${WHEP_DEPS_PREFIX}/lib/libssl.a
            ${WHEP_DEPS_PREFIX}/lib/libcrypto.a)

build_addon(inputstream.whep WHEP DEPLIBS)

target_link_libraries(inputstream.whep -Wl,--exclude-libs,ALL -Wl,--gc-sections)

include(CPack)
