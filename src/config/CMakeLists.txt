add_library(config STATIC loader.cpp)

target_include_directories(config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(config PUBLIC core PRIVATE yaml-cpp::yaml-cpp fmt::fmt main)
