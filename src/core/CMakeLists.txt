# The coupler's unified model and ports. Depends on nothing of ours except logging helpers for text formatting.
add_library(core STATIC tool_events.cpp)

target_include_directories(core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(core PUBLIC utils_logging PRIVATE main)
