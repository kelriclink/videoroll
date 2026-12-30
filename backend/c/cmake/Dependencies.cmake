add_library(vr_external_deps INTERFACE)

set(VR_LIBZIP_ROOT "" CACHE PATH "Prefix of an unpacked libzip development SDK")

if(VR_WITH_BACKEND_LIBRARIES OR VR_WITH_WHISPER_ZIP_FIXTURE_TEST)
    add_library(vr_libzip INTERFACE)
    if(VR_LIBZIP_ROOT)
        # A failed configure may have cached only part of a previous SDK.
        unset(_vr_zip_include CACHE)
        unset(_vr_zip_config_include CACHE)
        unset(_vr_zip_library CACHE)
        find_path(_vr_zip_include NAMES zip.h REQUIRED NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
            PATHS "${VR_LIBZIP_ROOT}/include")
        find_path(_vr_zip_config_include NAMES zipconf.h REQUIRED NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
            PATHS "${VR_LIBZIP_ROOT}/include"
                  "${VR_LIBZIP_ROOT}/include/${CMAKE_LIBRARY_ARCHITECTURE}"
                  "${VR_LIBZIP_ROOT}/lib/${CMAKE_LIBRARY_ARCHITECTURE}/libzip/include"
                  "${VR_LIBZIP_ROOT}/lib/libzip/include")
        find_library(_vr_zip_library NAMES zip REQUIRED NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
            PATHS "${VR_LIBZIP_ROOT}/lib/${CMAKE_LIBRARY_ARCHITECTURE}" "${VR_LIBZIP_ROOT}/lib")
        target_include_directories(vr_libzip SYSTEM INTERFACE "${_vr_zip_include}" "${_vr_zip_config_include}")
        target_link_libraries(vr_libzip INTERFACE "${_vr_zip_library}")
    elseif(NOT VR_WITH_BACKEND_LIBRARIES)
        # Keep the standalone fixture usable with explicit header/library paths.
        find_path(VR_WHISPER_ZIP_INCLUDE_DIR NAMES zip.h REQUIRED)
        find_library(VR_WHISPER_ZIP_LIBRARY NAMES zip REQUIRED)
        target_include_directories(vr_libzip SYSTEM INTERFACE "${VR_WHISPER_ZIP_INCLUDE_DIR}")
        target_link_libraries(vr_libzip INTERFACE "${VR_WHISPER_ZIP_LIBRARY}")
    else()
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(LIBZIP REQUIRED IMPORTED_TARGET libzip)
        target_link_libraries(vr_libzip INTERFACE PkgConfig::LIBZIP)
    endif()
endif()

if(VR_WITH_BACKEND_LIBRARIES)
    find_package(CURL REQUIRED)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBPQ REQUIRED IMPORTED_TARGET libpq)
    pkg_check_modules(LIBWEBSOCKETS REQUIRED IMPORTED_TARGET "libwebsockets>=4.3")
    pkg_check_modules(ICU_UC REQUIRED IMPORTED_TARGET icu-uc)
    pkg_check_modules(EXPAT REQUIRED IMPORTED_TARGET expat)

    target_link_libraries(vr_external_deps INTERFACE
        PkgConfig::LIBPQ
        CURL::libcurl
        OpenSSL::Crypto
        PkgConfig::LIBWEBSOCKETS
    )
endif()
