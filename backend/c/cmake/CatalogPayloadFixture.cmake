# Test-only source-fragment extraction. Hash pins deliberately fail closed
# if the reviewed pure parser changes; do not include the real transport macro.
set(_catalog_source "${CMAKE_CURRENT_SOURCE_DIR}/src/services/subtitle_remote_models.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_catalog_source}")
file(READ "${_catalog_source}" _catalog_text)
function(_vr_catalog_extract start end digest output)
    string(FIND "${_catalog_text}" "${start}" _a)
    string(FIND "${_catalog_text}" "${end}" _b)
    if(_a LESS 0 OR _b LESS_EQUAL _a)
        message(FATAL_ERROR "Reviewed pure catalog fragment boundary changed")
    endif()
    math(EXPR _n "${_b}-${_a}")
    string(SUBSTRING "${_catalog_text}" "${_a}" "${_n}" _part)
    string(SHA256 _hash "${_part}")
    if(NOT _hash STREQUAL digest)
        message(FATAL_ERROR "Reviewed pure catalog fragment digest changed")
    endif()
    set(${output} "${_part}" PARENT_SCOPE)
endfunction()
_vr_catalog_extract("static int reply(" "static bool present("
    "05a1e9e681e47dbc526a38f96b4598dbddb8fc6dcb7e8e11931ba7c0cfee0abf" _catalog_reply)
_vr_catalog_extract("static bool bounded_depth(" "static bool pinned_address("
    "21ac0539e83142cbafe2014cdf0e3999eb8319263cfcad83982185bb9a107b8e" _catalog_parser)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/vr_catalog_payload_fixture.inc"
    CONTENT "${_catalog_reply}${_catalog_parser}" @ONLY)
unset(_catalog_text)
unset(_catalog_reply)
unset(_catalog_parser)
unset(_catalog_source)
