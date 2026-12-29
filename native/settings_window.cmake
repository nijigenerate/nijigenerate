if(TARGET nijigenerate_runtime_core AND TARGET nijigenerate_window_base
        AND TARGET nijigenerate_renderer AND TARGET nijigenerate_io)
    set(_settings_window_sources
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/windows/settings.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/windows/settings_shortcuts.cpp")
    target_sources(nijigenerate_runtime_core PRIVATE ${_settings_window_sources})
    if(NIJIGENERATE_BUILD_EDITOR AND NIJIGENERATE_EDITOR_HAVE_MCP)
        set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/windows/settings.cpp"
            APPEND PROPERTY COMPILE_DEFINITIONS NIJIGENERATE_HAVE_MCP=1)
    endif()
    target_sources(nijigenerate_runtime_core PUBLIC
        FILE_SET settings_window_headers TYPE HEADERS BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
        FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/windows/settings.hpp"
            "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/windows/settings_templates.hpp")
    target_link_libraries(nijigenerate_runtime_core PUBLIC nijigenerate_window_base
        nijigenerate_io nijigenerate_autosave nijigenerate_renderer
        nijigenerate_label nijigenerate_button nijigenerate_dummy nijigenerate_tooltip)
    if(MSVC)
        set_property(SOURCE ${_settings_window_sources} APPEND PROPERTY COMPILE_OPTIONS /fp:strict)
    else()
        set_property(SOURCE ${_settings_window_sources} APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off -fno-fast-math)
    endif()
    unset(_settings_window_sources)
endif()
