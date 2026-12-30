cmake_minimum_required(VERSION 3.18)
project(sau_publish_recovery C)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_EXTENSIONS OFF)
set(VR_WITH_BACKEND_LIBRARIES ON CACHE BOOL "")
set(VR_WITH_SAU_PUBLISH_LIFECYCLE_DRAFT ON CACHE BOOL "")
find_package(PkgConfig REQUIRED)
pkg_check_modules(ICU_UC REQUIRED IMPORTED_TARGET icu-uc)
add_subdirectory(../.. backend EXCLUDE_FROM_ALL)

# Link the SAU path directly so unrelated workers need not be built or enabled.
add_executable(sau_publish_fixture driver.c
    ../../src/services/agent_verification.c
    ../../src/services/management.c
    ../../src/services/publish_cancel_reconcile.c
    ../../src/services/subtitle_request.c
    ../../src/services/sau_direct_admission.c
    ../../src/services/sau_publish_lifecycle_draft.c
    ../../src/services/sau_worker_observed_draft.c)
target_include_directories(sau_publish_fixture PRIVATE ../../src/services)
target_compile_definitions(sau_publish_fixture PRIVATE VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER=1)
target_compile_options(sau_publish_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -ffunction-sections)
target_link_options(sau_publish_fixture PRIVATE -Wl,--gc-sections)
target_link_libraries(sau_publish_fixture PRIVATE vr_db vr_app vr_crypto vr_storage vr_json vr_yyjson PkgConfig::ICU_UC m)
