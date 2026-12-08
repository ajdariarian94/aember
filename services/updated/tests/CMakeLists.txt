cmake_minimum_required(VERSION 3.16)

find_package(
  GTest
  CONFIG
  REQUIRED
)

add_executable(
  updated-unittest
  src/updated.cpp
)

target_link_libraries(
  updated-unittest
  PRIVATE aember-updated-core
          GTest::gtest_main
)

add_test(
  NAME updated-unittest
  COMMAND updated-unittest
)

install(
  TARGETS updated-unittest
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/tests
)
