# Only opted-in synthetic fixtures extract these exact reviewed pure functions.
function(_vr_translation_extract file start end digest output)
    set(_source "${CMAKE_CURRENT_SOURCE_DIR}/src/services/${file}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_source}")
    file(READ "${_source}" _text)
    string(FIND "${_text}" "${start}" _a)
    string(FIND "${_text}" "${end}" _b)
    if(_a LESS 0 OR _b LESS_EQUAL _a)
        message(FATAL_ERROR "Reviewed pure translation fragment boundary changed")
    endif()
    math(EXPR _n "${_b}-${_a}")
    string(SUBSTRING "${_text}" "${_a}" "${_n}" _part)
    string(SHA256 _hash "${_part}")
    if(NOT _hash STREQUAL digest)
        message(FATAL_ERROR "Reviewed pure translation fragment digest changed")
    endif()
    set(${output} "${_part}" PARENT_SCOPE)
endfunction()
_vr_translation_extract("management.c" "bool vr_management_trim_unicode_space(" "static bool url_is_allowed("
    "452435ed6e6004f78f7336ad6c033a38f63e52f2f2766a99fd22200204320783" _trim)
_vr_translation_extract("model_usage.c" "static yyjson_val *last(" "static bool reported_count("
    "f5fb02bfe603f7385dd0e6bf85c61f7104824d704a600a36b8d2b6008b28312f" _counts)
_vr_translation_extract("translate_test.c" "typedef struct {const char *s;size_t n;} text;" "static bool valid_chars("
    "21ea2ad123f77ce992d3579bd2dab5b0e1e3dad889398244abcf4102c7c4c4c6" _helpers)
_vr_translation_extract("translate_test.c" "static bool value_depth(" "\n/* Original settings::effective"
    "89318cf8d74b3ade695523e0aad5e92c12e2551ec09fb2f2a19e07e23be61a90" _response)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/vr_translation_receipt_fixture.inc"
    CONTENT "${_trim}${_counts}${_helpers}${_response}" @ONLY)
unset(_trim)
unset(_counts)
unset(_helpers)
unset(_response)
