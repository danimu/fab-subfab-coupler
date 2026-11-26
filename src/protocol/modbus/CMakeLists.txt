# Modbus TCP wire format and an asynchronous client. No knowledge of any particular device.
add_library(protocol_modbus STATIC
        mbap_framer.cpp
        modbus_client.cpp
        modbus_codec.cpp)

target_include_directories(protocol_modbus PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(protocol_modbus PUBLIC utils_logging asio::asio PRIVATE main)
