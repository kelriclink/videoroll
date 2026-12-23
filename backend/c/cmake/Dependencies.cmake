add_library(vr_external_deps INTERFACE)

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
