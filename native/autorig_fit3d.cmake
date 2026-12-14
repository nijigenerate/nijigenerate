if(TARGET nijigenerate_runtime_core AND NOT TARGET nijigenerate_autorig_fit3d)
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
        src/nijigenerate/autorig/fit3d/trunk.cpp)
    function(_ng_embed_autorig_template name symbol)
        set(input "${CMAKE_CURRENT_LIST_DIR}/../res/autorig/templates/${name}.json")
        set(output "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d/${name}_embedded.hpp")
        set(generator "${CMAKE_CURRENT_LIST_DIR}/../cmake/EmbedAutoRigTemplate.cmake")
        add_custom_command(OUTPUT "${output}"
            COMMAND "${CMAKE_COMMAND}" "-DINPUT=${input}" "-DOUTPUT=${output}" "-DSYMBOL=${symbol}" -P "${generator}"
            DEPENDS "${input}" "${generator}"
            VERBATIM)
        target_sources(nijigenerate_autorig_fit3d PRIVATE "${output}")
    endfunction()
    _ng_embed_autorig_template(m40_body m40TemplateChunks)
    _ng_embed_autorig_template(m40_garments garmentLibraryChunks)
    _ng_embed_autorig_template(hand handTemplateChunks)
    _ng_embed_autorig_template(foot footTemplateChunks)
    _ng_embed_autorig_template(torso torsoTemplateChunks)
    target_compile_features(nijigenerate_autorig_fit3d PUBLIC cxx_std_20)
    if(MSVC)
        target_compile_options(nijigenerate_autorig_fit3d PRIVATE /utf-8)
    endif()
    target_include_directories(nijigenerate_autorig_fit3d PUBLIC "${CMAKE_CURRENT_LIST_DIR}/src"
        PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/autorig-fit3d")
    target_link_libraries(nijigenerate_autorig_fit3d PRIVATE Boost::json nicxlive::imagefmt)
    target_sources(nijigenerate_autorig_fit3d PUBLIC FILE_SET HEADERS
        BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
        FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/autorig/fit3d/fit.hpp")
endif()
