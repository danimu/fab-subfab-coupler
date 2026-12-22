# Link A: the tool (EDA now, HSMS later) -> normalized events in core.
add_library(link_tool STATIC eda_client.cpp)

target_include_directories(link_tool PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(link_tool PUBLIC core config fab_proto asio::asio PRIVATE fmt::fmt main)
