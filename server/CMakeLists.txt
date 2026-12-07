cmake_minimum_required(VERSION 3.25)
project(glassd LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
find_package(LibDataChannel REQUIRED)
find_package(nlohmann_json REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET
  wayland-client gbm libdrm xkbcommon opus libpipewire-0.3
  libavcodec libavfilter libavutil libva)

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/protocols)
set(GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/protocols)
file(MAKE_DIRECTORY ${GEN_DIR})
set(PROTO_SOURCES)
foreach(proto
    ext-foreign-toplevel-list-v1
    ext-image-capture-source-v1
    ext-image-copy-capture-v1
    linux-dmabuf-v1
    wlr-virtual-pointer-unstable-v1
    virtual-keyboard-unstable-v1)
  set(xml ${PROTO_DIR}/${proto}.xml)
  add_custom_command(
    OUTPUT ${GEN_DIR}/${proto}.h ${GEN_DIR}/${proto}.c
    COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${GEN_DIR}/${proto}.h
    COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${GEN_DIR}/${proto}.c
    DEPENDS ${xml})
  list(APPEND PROTO_SOURCES ${GEN_DIR}/${proto}.c ${GEN_DIR}/${proto}.h)
endforeach()

add_executable(glassd
  src/main.cpp
  src/capture.cpp
  src/encoder.cpp
  src/audio.cpp
  src/input.cpp
  src/session.cpp
  src/sysinfo.cpp
  ${PROTO_SOURCES})
target_include_directories(glassd PRIVATE ${GEN_DIR} src)
target_link_libraries(glassd PRIVATE LibDataChannel::LibDataChannel nlohmann_json::nlohmann_json PkgConfig::DEPS)
target_compile_options(glassd PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
install(TARGETS glassd)

add_executable(glass-bench src/bench.cpp src/capture.cpp src/encoder.cpp ${PROTO_SOURCES})
target_include_directories(glass-bench PRIVATE ${GEN_DIR} src)
target_link_libraries(glass-bench PRIVATE PkgConfig::DEPS)
