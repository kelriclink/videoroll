# Included only by VR_WITH_H1_RECOMMEND_FIXED_CORE_DRAFT, itself OFF.
# Exact independently reviewed non-secret build inputs, never a DNS lookup.
# Validation is structural; freshness and real provisioned owner are separate.
foreach(name MODEL_BASE MODEL_ENDPOINT MODEL_PIN PARTITION_PIN PROVIDER_ID MODEL_ID)
    set(VR_H1_RECOMMEND_${name} "" CACHE STRING "Exact independently provisioned H1 recommendation ${name}")
    if("${VR_H1_RECOMMEND_${name}}" STREQUAL "")
        message(FATAL_ERROR "Missing independently provisioned H1 recommendation ${name}")
    endif()
endforeach()

# Match the strict public IPv4 gate in the C source. Canonical decimal only.
function(vr_h1_validate_public_pin pin)
    if(NOT "${pin}" MATCHES "^(0|[1-9][0-9]?[0-9]?)[.](0|[1-9][0-9]?[0-9]?)[.](0|[1-9][0-9]?[0-9]?)[.](0|[1-9][0-9]?[0-9]?)$")
        message(FATAL_ERROR "H1 recommendation requires canonical IPv4 pins")
    endif()
    set(a "${CMAKE_MATCH_1}")
    set(b "${CMAKE_MATCH_2}")
    set(c "${CMAKE_MATCH_3}")
    set(d "${CMAKE_MATCH_4}")
    if(a GREATER 255 OR b GREATER 255 OR c GREATER 255 OR d GREATER 255 OR
       a EQUAL 0 OR a EQUAL 10 OR a EQUAL 127 OR a GREATER_EQUAL 224 OR
       (a EQUAL 100 AND b GREATER_EQUAL 64 AND b LESS 128) OR
       (a EQUAL 169 AND b EQUAL 254) OR
       (a EQUAL 172 AND b GREATER_EQUAL 16 AND b LESS_EQUAL 31) OR
       (a EQUAL 192 AND (b EQUAL 168 OR b EQUAL 0 OR b EQUAL 2 OR
         (b EQUAL 88 AND c EQUAL 99))) OR
       (a EQUAL 198 AND (b EQUAL 18 OR b EQUAL 19 OR (b EQUAL 51 AND c EQUAL 100))) OR
       (a EQUAL 203 AND b EQUAL 0 AND c EQUAL 113))
        message(FATAL_ERROR "H1 recommendation pin outside qualified public IPv4 bounds")
    endif()
endfunction()
vr_h1_validate_public_pin("${VR_H1_RECOMMEND_MODEL_PIN}")
vr_h1_validate_public_pin("${VR_H1_RECOMMEND_PARTITION_PIN}")
if(VR_H1_RECOMMEND_MODEL_PIN STREQUAL VR_H1_RECOMMEND_PARTITION_PIN)
    message(FATAL_ERROR "H1 recommendation origins must have separate pins")
endif()
if(NOT VR_H1_RECOMMEND_MODEL_BASE MATCHES "^https://([a-z0-9.-]+)/v1$")
    message(FATAL_ERROR "H1 recommendation requires an exact canonical HTTPS DNS base")
endif()
set(host "${CMAKE_MATCH_1}")
string(LENGTH "${host}" host_len)
if(host_len GREATER 253 OR host STREQUAL "member.bilibili.com" OR
   NOT host MATCHES "[a-z]" OR NOT host MATCHES "[.]" OR
   host MATCHES "^[:.-]|[.-]$|[.][.]")
    message(FATAL_ERROR "H1 recommendation model host outside qualified bounds")
endif()
string(REPLACE "." ";" labels "${host}")
foreach(label IN LISTS labels)
    string(LENGTH "${label}" label_len)
    if(label_len GREATER 63 OR NOT label MATCHES "^[a-z0-9]([a-z0-9-]*[a-z0-9])?$")
        message(FATAL_ERROR "H1 recommendation model DNS label outside qualified bounds")
    endif()
endforeach()
if(NOT VR_H1_RECOMMEND_MODEL_ENDPOINT STREQUAL "${VR_H1_RECOMMEND_MODEL_BASE}/chat/completions")
    message(FATAL_ERROR "H1 recommendation requires exact model endpoint")
endif()
# Conservative identifier subset prevents CMake list/C string escaping.
foreach(name PROVIDER_ID MODEL_ID)
    string(LENGTH "${VR_H1_RECOMMEND_${name}}" n)
    if(n GREATER 256 OR NOT VR_H1_RECOMMEND_${name} MATCHES "^[A-Za-z0-9_.:/-]+$")
        message(FATAL_ERROR "H1 recommendation identifier outside qualified literal bounds")
    endif()
endforeach()

# Object exports only the private bounded H1 entry. Public preflight,
# legacy and owned wrappers remain solely in normal vr_services.
add_library(vr_h1_recommend_fixed_core_draft OBJECT EXCLUDE_FROM_ALL
    src/services/bilibili_recommend_trusted.c)
target_link_libraries(vr_h1_recommend_fixed_core_draft PRIVATE
    vr_services vr_external_deps vr_yyjson)
target_compile_options(vr_h1_recommend_fixed_core_draft PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
target_compile_definitions(vr_h1_recommend_fixed_core_draft PRIVATE
    VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT=1
    VR_WITH_BILI_RECOMMEND_TRUSTED_TRANSPORT=1
    VR_BILI_RECOMMEND_MODEL_BASE="${VR_H1_RECOMMEND_MODEL_BASE}"
    VR_BILI_RECOMMEND_MODEL_ENDPOINT="${VR_H1_RECOMMEND_MODEL_ENDPOINT}"
    VR_BILI_RECOMMEND_MODEL_PIN="${VR_H1_RECOMMEND_MODEL_PIN}"
    VR_BILI_RECOMMEND_PARTITION_PIN="${VR_H1_RECOMMEND_PARTITION_PIN}"
    VR_BILI_RECOMMEND_PROVIDER_ID="${VR_H1_RECOMMEND_PROVIDER_ID}"
    VR_BILI_RECOMMEND_MODEL_ID="${VR_H1_RECOMMEND_MODEL_ID}")
target_sources(vr_h1_owned_recommend_draft PRIVATE
    $<TARGET_OBJECTS:vr_h1_recommend_fixed_core_draft>)
target_compile_definitions(vr_h1_owned_recommend_draft PRIVATE VR_H1_RECOMMEND_PRIVATE_CORE=1)
