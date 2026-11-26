find_package(Threads REQUIRED)

add_library(utils_logging STATIC
        logging/message.h
        logging/message.cpp
        logging/backend.cpp
        logging/log_service.cpp
        logging/logger.cpp)

target_include_directories(utils_logging PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(utils_logging PUBLIC fmt::fmt Threads::Threads PRIVATE main)
target_compile_features(utils_logging PUBLIC cxx_std_20)  # needed for compile-time format checks
