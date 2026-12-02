cmake_minimum_required(VERSION 3.22.1)
project(waycomp_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(waycomp_jni SHARED
    waycomp_jni.cpp
    ahb_presenter.cpp
    ../../../../termux-waycomp/src/ipc_wire.c
    ../../../../termux-waycomp/src/diag_counters.c
)

target_include_directories(waycomp_jni PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../termux-waycomp/include
)

find_library(ANDROID_LIB android)
find_library(NATIVEWINDOW_LIB nativewindow)
find_library(VULKAN_LIB vulkan)
find_library(LOG_LIB log)

target_link_libraries(waycomp_jni PRIVATE
    ${ANDROID_LIB}
    ${NATIVEWINDOW_LIB}
    ${VULKAN_LIB}
    ${LOG_LIB}
)
