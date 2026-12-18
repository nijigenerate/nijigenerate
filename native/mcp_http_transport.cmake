# The HTTP listener owns and joins the connection workers.
if(TARGET nijigenerate_core AND NOT TARGET nijigenerate_http_task_runtime)
    add_library(nijigenerate_http_task_runtime STATIC
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_event_runtime.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_task_runtime.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_auth_time.hpp")
    target_compile_features(nijigenerate_http_task_runtime PUBLIC cxx_std_20)
    target_include_directories(nijigenerate_http_task_runtime PUBLIC "${CMAKE_CURRENT_LIST_DIR}/src")
    target_sources(nijigenerate_http_task_runtime PUBLIC FILE_SET http_task_headers TYPE HEADERS
        BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
        FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/auth_wait.hpp"
            "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_task_runtime.hpp"
            "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_event_runtime.hpp")
    target_link_libraries(nijigenerate_http_task_runtime PUBLIC
        nijigenerate_core Threads::Threads nijigenerate_phobos_stdio Boost::headers)
    if(WIN32)
        target_link_libraries(nijigenerate_http_task_runtime PRIVATE ws2_32 mswsock user32)
    endif()
endif()

if(BUILD_TESTING AND TARGET nijigenerate_http_task_runtime)
    add_executable(nijigenerate_mcp_connection_probe "${CMAKE_CURRENT_LIST_DIR}/tests/mcp_queue/connection_probe.cpp")
    target_link_libraries(nijigenerate_mcp_connection_probe PRIVATE nijigenerate_http_task_runtime)
    add_test(NAME native_mcp_connections COMMAND nijigenerate_mcp_connection_probe)
    set_tests_properties(native_mcp_connections PROPERTIES TIMEOUT 20)
endif()

# Threaded HTTP server; the SDK and auth providers share runtime_core.
if(TARGET nijigenerate_runtime_core AND TARGET nijigenerate_http_task_runtime)
    target_sources(nijigenerate_runtime_core PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_transport.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_request_header.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_status.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_chunk_writer.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_error_body.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_auth_time.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_route_match.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_sessions.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_request_url.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_request_loop.hpp")
    target_sources(nijigenerate_runtime_core PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_source_log.hpp")
    target_sources(nijigenerate_runtime_core PUBLIC FILE_SET mcp_http_headers TYPE HEADERS
        BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
        FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/http_transport.hpp")
    target_link_libraries(nijigenerate_runtime_core
        PUBLIC nijigenerate_acp_stdio nijigenerate_http_task_runtime)
    if(NIJIGENERATE_MCP_LOG)
        target_compile_definitions(nijigenerate_runtime_core PRIVATE NIJIGENERATE_MCP_LOG=1)
    endif()
    if(WIN32)
        target_link_libraries(nijigenerate_runtime_core PRIVATE ws2_32 mswsock)
    endif()
endif()
