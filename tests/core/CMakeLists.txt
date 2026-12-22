add_executable(core_test
    decision_test.cpp
    tool_state_test.cpp
)
target_link_libraries(core_test PRIVATE core GTest::gtest_main main)
gtest_discover_tests(core_test)
