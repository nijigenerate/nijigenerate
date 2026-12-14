if(TARGET nijigenerate_runtime_core AND NOT TARGET nijigenerate_autorig_fit3d)
    set(_ng_body_template "${CMAKE_CURRENT_LIST_DIR}/../res/autorig/templates/m40_body.json")
    set(_ng_body_header "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d/m40_body_embedded.hpp")
    set(_ng_body_embed "${CMAKE_CURRENT_LIST_DIR}/tools/embed_autorig_body_template.py")
    if(NOT NIJIGENERATE_PYTHON)
        find_program(NIJIGENERATE_PYTHON NAMES python3 python REQUIRED)
    endif()
    add_custom_command(OUTPUT "${_ng_body_header}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d"
        COMMAND "${NIJIGENERATE_PYTHON}" "${_ng_body_embed}" "${_ng_body_template}" "${_ng_body_header}"
        DEPENDS "${_ng_body_template}" "${_ng_body_embed}"
        VERBATIM)
    foreach(_ng_part IN ITEMS hand foot torso)
        set(_ng_part_template "${CMAKE_CURRENT_LIST_DIR}/../res/autorig/templates/${_ng_part}.json")
        set(_ng_part_header "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d/${_ng_part}_embedded.hpp")
        add_custom_command(OUTPUT "${_ng_part_header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d"
            COMMAND "${NIJIGENERATE_PYTHON}" "${_ng_body_embed}" "${_ng_part_template}" "${_ng_part_header}"
                "${_ng_part}TemplateChunks"
            DEPENDS "${_ng_part_template}" "${_ng_body_embed}"
            VERBATIM)
        list(APPEND _ng_part_headers "${_ng_part_header}")
    endforeach()
    set(_ng_garments "${CMAKE_CURRENT_LIST_DIR}/../res/autorig/templates/m40_garments.json")
    set(_ng_garment_header "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d/m40_garments_embedded.hpp")
    add_custom_command(OUTPUT "${_ng_garment_header}"
        COMMAND "${NIJIGENERATE_PYTHON}" "${_ng_body_embed}" "${_ng_garments}" "${_ng_garment_header}" garmentLibraryChunks
        DEPENDS "${_ng_garments}" "${_ng_body_embed}"
        VERBATIM)
    add_library(nijigenerate_autorig_fit3d STATIC
        src/nijigenerate/autorig/fit3d/template.cpp
        src/nijigenerate/autorig/fit3d/template_fit.cpp
        src/nijigenerate/autorig/fit3d/artwork.cpp
        src/nijigenerate/autorig/fit3d/geometry.cpp
        src/nijigenerate/autorig/fit3d/mask_geometry.cpp
        src/nijigenerate/autorig/fit3d/section_registration.cpp
        src/nijigenerate/autorig/fit3d/underbody.cpp
        src/nijigenerate/autorig/fit3d/fit.cpp
        src/nijigenerate/autorig/fit3d/garments.cpp
        src/nijigenerate/autorig/fit3d/depth.cpp
        src/nijigenerate/autorig/fit3d/joined_shell.cpp
        src/nijigenerate/autorig/fit3d/layers.cpp
        src/nijigenerate/autorig/fit3d/skirt.cpp
        src/nijigenerate/autorig/fit3d/painted_geometry.cpp
        src/nijigenerate/autorig/fit3d/skin.cpp
        src/nijigenerate/autorig/fit3d/chest.cpp
        src/nijigenerate/autorig/fit3d/arm.cpp
        src/nijigenerate/autorig/fit3d/neutral.cpp
        src/nijigenerate/autorig/fit3d/neutral_fit.cpp
        src/nijigenerate/autorig/fit3d/roles.cpp
        src/nijigenerate/autorig/fit3d/trunk.cpp
        "${_ng_body_header}" "${_ng_garment_header}" ${_ng_part_headers})
    target_compile_features(nijigenerate_autorig_fit3d PUBLIC cxx_std_20)
    target_include_directories(nijigenerate_autorig_fit3d PUBLIC "${CMAKE_CURRENT_LIST_DIR}/src"
        PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d")
    target_link_libraries(nijigenerate_autorig_fit3d PRIVATE Boost::json nicxlive::imagefmt)
    target_sources(nijigenerate_autorig_fit3d PUBLIC FILE_SET HEADERS
        BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
        FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/autorig/fit3d/fit.hpp")
endif()
