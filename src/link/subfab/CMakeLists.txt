# Link B: the abatement unit over Modbus (register map, status decoding, poller, device controller).
add_library(link_subfab STATIC
        abatement_poller.cpp
        abatement_status.cpp
        device_controller.cpp)

target_include_directories(link_subfab PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(link_subfab PUBLIC protocol_modbus config utils_logging asio::asio core PRIVATE main)
