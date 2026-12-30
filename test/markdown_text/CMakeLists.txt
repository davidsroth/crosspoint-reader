add_executable(MarkdownTextTest
  MarkdownTextTest.cpp
  ${REPO_ROOT}/src/util/MarkdownText.cpp
)
target_link_libraries(MarkdownTextTest PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(MarkdownTextTest)
