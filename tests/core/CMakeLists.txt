include(GoogleTest)

add_executable(core_test control_test.cpp)
target_link_libraries(core_test PRIVATE core GTest::gtest_main)
gtest_discover_tests(core_test)
