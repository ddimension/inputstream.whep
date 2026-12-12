# WHEP client transport (RFC 9725) on static libdatachannel + OpenSSL. Self-contained: no Kodi headers, no addon code.
# Usage: add_subdirectory(lib/whep-client) after setting WHEP_DEPS_PREFIX (prefix with include/ and lib/ of the static deps).
# Target: whep-client (static, PIC); its include dir (WHEPTransport.h) is exported publicly.
cmake_minimum_required(VERSION 3.5...4.0)
if(NOT TARGET whep-client)
  if(NOT WHEP_DEPS_PREFIX)
    message(FATAL_ERROR "whep-client: set WHEP_DEPS_PREFIX to the static libdatachannel/OpenSSL prefix")
  endif()
  set(CMAKE_CXX_STANDARD 17)
  add_library(whep-client STATIC WHEPTransport.cpp WHEPTransport.h)
  set_target_properties(whep-client PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if(WIN32)
    target_compile_definitions(whep-client PRIVATE RTC_STATIC NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()
  target_include_directories(whep-client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} PRIVATE ${WHEP_DEPS_PREFIX}/include)
endif()
