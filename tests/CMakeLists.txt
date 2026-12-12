# Host test tool for the playback engine (no Kodi): cmake -S tests -B build && make -C build -j6
cmake_minimum_required(VERSION 3.5...4.0)
project(whep-is-probe CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(DEPS "$ENV{WHEP_DEPS_PREFIX}" CACHE PATH "static deps prefix (ci/build-deps.sh linux-x86_64)")
set(COMMON "${CMAKE_CURRENT_SOURCE_DIR}/../lib/whep-client" CACHE PATH "whep-client directory")
find_package(Threads REQUIRED)
add_executable(whep-is-probe whep-is-probe.cpp ../src/WhepSession.cpp ${COMMON}/WHEPTransport.cpp)
target_include_directories(whep-is-probe PRIVATE ${DEPS}/include ${COMMON} ../src)
target_compile_options(whep-is-probe PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(whep-is-probe PRIVATE
  ${DEPS}/lib/libdatachannel.a ${DEPS}/lib/libjuice.a ${DEPS}/lib/libsrtp2.a ${DEPS}/lib/libusrsctp.a
  ${DEPS}/lib/libssl.a ${DEPS}/lib/libcrypto.a Threads::Threads ${CMAKE_DL_LIBS})

# a standards-only WHEP server (libdatachannel) to test the generic mode without third party software
add_executable(whep-test-server whep-test-server.cpp)
target_include_directories(whep-test-server PRIVATE ${DEPS}/include)
target_compile_options(whep-test-server PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(whep-test-server PRIVATE
  ${DEPS}/lib/libdatachannel.a ${DEPS}/lib/libjuice.a ${DEPS}/lib/libsrtp2.a ${DEPS}/lib/libusrsctp.a
  ${DEPS}/lib/libssl.a ${DEPS}/lib/libcrypto.a Threads::Threads ${CMAKE_DL_LIBS})

# unit test of the control channel event parsing (signal / descramble), no network
add_executable(whep-ctl-test whep-ctl-test.cpp ${COMMON}/WHEPTransport.cpp)
target_include_directories(whep-ctl-test PRIVATE ${DEPS}/include ${COMMON})
target_compile_options(whep-ctl-test PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(whep-ctl-test PRIVATE
  ${DEPS}/lib/libdatachannel.a ${DEPS}/lib/libjuice.a ${DEPS}/lib/libsrtp2.a ${DEPS}/lib/libusrsctp.a
  ${DEPS}/lib/libssl.a ${DEPS}/lib/libcrypto.a Threads::Threads ${CMAKE_DL_LIBS})

# offline test of the audio drift control (src/AudioDrift.h), no dependencies: run it, exit code 0 = pass
add_executable(audio-drift-test audio-drift-test.cpp)
target_include_directories(audio-drift-test PRIVATE ../src)
target_compile_options(audio-drift-test PRIVATE -Wall -Wextra)
