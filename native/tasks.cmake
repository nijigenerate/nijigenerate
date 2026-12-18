find_package(Threads REQUIRED)
add_library(nijigenerate_tasks STATIC src/nijigenerate/core/tasks.cpp)
target_link_libraries(nijigenerate_tasks PUBLIC nijigenerate_core Threads::Threads)
target_sources(nijigenerate_tasks PUBLIC
    FILE_SET task_headers TYPE HEADERS
    BASE_DIRS "${CMAKE_CURRENT_LIST_DIR}/src"
    FILES "${CMAKE_CURRENT_LIST_DIR}/src/nijigenerate/core/tasks.hpp")
