cmake_minimum_required(VERSION 3.5...4.0)
project(inputstream.whep)

find_package(Kodi REQUIRED)

set(CMAKE_CXX_STANDARD 17)

# the WHEP transport shared with pvr.hts: vendored in whep-common/ for now (override with -DWHEP_COMMON_DIR=...,
# e.g. when it moves into pvr.hts as a git submodule); static libdatachannel + OpenSSL
if(NOT WHEP_COMMON_DIR)
  set(WHEP_COMMON_DIR "${PROJECT_SOURCE_DIR}/whep-common")
endif()
if(DEFINED ENV{WHEP_DEPS_PREFIX})
  set(WHEP_DEPS_PREFIX "$ENV{WHEP_DEPS_PREFIX}")
elseif(NOT WHEP_DEPS_PREFIX)
  set(WHEP_DEPS_PREFIX "${PROJECT_SOURCE_DIR}/../deps/android-armv7")
endif()
foreach(_lib datachannel juice srtp2 usrsctp ssl crypto)
  if(NOT EXISTS "${WHEP_DEPS_PREFIX}/lib/lib${_lib}.a")
    message(FATAL_ERROR "WHEP dependency lib${_lib}.a not found in ${WHEP_DEPS_PREFIX}/lib (run ci/build-deps.sh)")
  endif()
endforeach()

include_directories(${KODI_INCLUDE_DIR}/.. ${WHEP_DEPS_PREFIX}/include ${WHEP_COMMON_DIR} ${PROJECT_SOURCE_DIR}/src)
add_compile_options(-fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections)

set(WHEP_SOURCES src/addon.cpp
                 src/WhepInputStream.cpp
                 src/WhepInputStream.h
                 src/WhepSession.cpp
                 src/WhepSession.h)

# the shared transport (outside this project's directory) as a static library
add_library(whep-common STATIC ${WHEP_COMMON_DIR}/WHEPTransport.cpp ${WHEP_COMMON_DIR}/WHEPTransport.h)
set_target_properties(whep-common PROPERTIES POSITION_INDEPENDENT_CODE ON)

set(DEPLIBS whep-common
            ${WHEP_DEPS_PREFIX}/lib/libdatachannel.a
            ${WHEP_DEPS_PREFIX}/lib/libjuice.a
            ${WHEP_DEPS_PREFIX}/lib/libsrtp2.a
            ${WHEP_DEPS_PREFIX}/lib/libusrsctp.a
            ${WHEP_DEPS_PREFIX}/lib/libssl.a
            ${WHEP_DEPS_PREFIX}/lib/libcrypto.a)

build_addon(inputstream.whep WHEP DEPLIBS)

target_link_libraries(inputstream.whep -Wl,--exclude-libs,ALL -Wl,--gc-sections)

include(CPack)
