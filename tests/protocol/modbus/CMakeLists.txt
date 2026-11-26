add_executable(protocol_modbus_test
        mbap_framer_test.cpp
        modbus_client_test.cpp
        modbus_codec_test.cpp)
target_link_libraries(protocol_modbus_test PRIVATE protocol_modbus GTest::gtest_main main)
gtest_discover_tests(protocol_modbus_test)
