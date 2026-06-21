cmake_minimum_required(VERSION 3.13)
project(multistream_poc C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(LIBDRM REQUIRED libdrm)
pkg_check_modules(CAIRO IMPORTED_TARGET REQUIRED cairo)
pkg_search_module(gstreamer REQUIRED IMPORTED_TARGET gstreamer-1.0>=1.4)
pkg_search_module(gstreamer-app REQUIRED IMPORTED_TARGET gstreamer-app-1.0>=1.4)

find_path(RGA_INCLUDE_DIRS NAMES rga.h rga/rga.h)
find_library(RGA_LIBRARIES NAMES rga librga)

add_executable(multistream_poc
    src/drm.c
    src/main.cpp
    src/pip_compositor.cpp
)

target_include_directories(multistream_poc PRIVATE
    ${LIBDRM_INCLUDE_DIRS}
    ${RGA_INCLUDE_DIRS}
)

target_link_libraries(multistream_poc
    rockchip_mpp
    drm
    PkgConfig::CAIRO
    PkgConfig::gstreamer
    PkgConfig::gstreamer-app
    Threads::Threads
    m
    ${RGA_LIBRARIES}
)
