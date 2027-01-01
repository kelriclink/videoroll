cmake_minimum_required(VERSION 3.18)
project(configured_system_paths_test LANGUAGES C)
enable_testing()
set(VR_WITH_BACKEND_LIBRARIES ON CACHE BOOL "Build the backend services")
add_subdirectory(../.. backend)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_executable(vr_configured_system_paths_test dubbing_paths.c)
target_include_directories(vr_configured_system_paths_test PRIVATE ../../src/services)
target_link_libraries(vr_configured_system_paths_test PRIVATE vr_services)
# The fixture includes the real private process helpers; discard unrelated
# control handlers rather than running a database or native resident service.
target_compile_options(vr_configured_system_paths_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(vr_configured_system_paths_test PRIVATE -Wl,--gc-sections)

add_executable(vr_configured_embedding_root_test embedding_root.c)
target_include_directories(vr_configured_embedding_root_test PRIVATE ../../src/services)
target_link_libraries(vr_configured_embedding_root_test PRIVATE vr_services)

foreach(target vr_configured_system_paths_test vr_configured_embedding_root_test)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    set_target_properties(${target} PROPERTIES C_STANDARD 17 C_EXTENSIONS OFF)
endforeach()

add_test(NAME configured_system_paths COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/verify.py
    $<TARGET_FILE:vr_configured_system_paths_test>
    $<TARGET_FILE:vr_configured_embedding_root_test>)
set_tests_properties(configured_system_paths PROPERTIES TIMEOUT 30)
