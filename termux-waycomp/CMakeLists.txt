cmake_minimum_required(VERSION 3.20)
project(termux-waycomp VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(waycomp_core STATIC
    src/ipc_wire.c
    src/drm_virt.c
    src/damage_ring.c
    src/diag_counters.c
    src/wl_surface_state.c
    src/dmabuf_validator.c
)
target_include_directories(waycomp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(waycomp_core PRIVATE -Wall -Wextra -Werror)
target_link_libraries(waycomp_core PUBLIC Threads::Threads)

find_package(PkgConfig QUIET)
if(NOT ANDROID AND PkgConfig_FOUND)
    pkg_check_modules(WAYLAND_SERVER wayland-server)
    pkg_check_modules(VULKAN vulkan)
endif()

add_executable(termux-waycomp
    src/cli/waycomp_ctl.c
)
target_link_libraries(termux-waycomp PRIVATE waycomp_core)

add_executable(termux-waycompd
    src/waycomp_host.c
    src/vk_ahb_bridge.c
)
target_link_libraries(termux-waycompd PRIVATE waycomp_core)
if(WAYLAND_SERVER_FOUND)
    target_include_directories(termux-waycompd PRIVATE ${WAYLAND_SERVER_INCLUDE_DIRS})
    target_link_libraries(termux-waycompd PRIVATE ${WAYLAND_SERVER_LIBRARIES})
endif()
if(ANDROID)
    target_link_libraries(termux-waycompd PRIVATE android nativewindow vulkan log)
elseif(VULKAN_FOUND)
    target_include_directories(termux-waycompd PRIVATE ${VULKAN_INCLUDE_DIRS})
    target_link_libraries(termux-waycompd PRIVATE ${VULKAN_LIBRARIES})
endif()

enable_testing()
add_executable(waycomp_core_tests tests/test_core.c)
target_link_libraries(waycomp_core_tests PRIVATE waycomp_core)
add_test(NAME waycomp_core_tests COMMAND waycomp_core_tests)

install(TARGETS termux-waycomp termux-waycompd RUNTIME DESTINATION bin)
install(FILES scripts/termux-waycomp-proot-env.sh DESTINATION bin
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
install(FILES etc/termux-waycomp.conf DESTINATION etc)
