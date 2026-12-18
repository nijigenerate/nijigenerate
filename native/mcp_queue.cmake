# Production main-thread queue and its native concurrency test.
find_package(Threads REQUIRED)
add_library(nijigenerate_mcp_queue STATIC
    "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/task/task.cpp")
target_compile_features(nijigenerate_mcp_queue PUBLIC cxx_std_20)
target_sources(nijigenerate_mcp_queue PUBLIC FILE_SET mcp_queue_headers TYPE HEADERS
    BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
    FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/task/task.hpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/api/mcp/task.hpp")
target_include_directories(nijigenerate_mcp_queue PUBLIC "${CMAKE_CURRENT_LIST_DIR}/src")
target_link_libraries(nijigenerate_mcp_queue PUBLIC Threads::Threads nicxlive::common nijigenerate_core)

if(BUILD_TESTING)
    add_executable(nijigenerate_mcp_queue_probe "${CMAKE_CURRENT_LIST_DIR}/tests/mcp_queue/queue_probe.cpp")
    target_link_libraries(nijigenerate_mcp_queue_probe PRIVATE nijigenerate_mcp_queue)
    add_test(NAME native_mcp_queue COMMAND nijigenerate_mcp_queue_probe)
    set_tests_properties(native_mcp_queue PROPERTIES TIMEOUT 30)
endif()
