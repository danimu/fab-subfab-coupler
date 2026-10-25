add_subdirectory(core)

add_executable(coupler main.cpp)
target_link_libraries(coupler PRIVATE core)