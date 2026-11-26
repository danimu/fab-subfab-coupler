add_subdirectory(utils)
add_subdirectory(core)
add_subdirectory(protocol)
add_subdirectory(link)
add_subdirectory(config)

add_executable(coupler main.cpp)
target_link_libraries(coupler PRIVATE core link_tool link_subfab config main)
