cmake_minimum_required(VERSION 3.16)

find_package(
  GTest
  CONFIG
  REQUIRED
)

add_executable(
  slots-unittest
  src/slots.cpp
)

target_include_directories(
  slots-unittest
  PRIVATE ${AEMBER_TEST_SUPPORT_DIR}
)

target_link_libraries(
  slots-unittest
  PRIVATE aember-libs::utils::slots
          GTest::gtest_main
)

add_test(
  NAME slots-unittest
  COMMAND slots-unittest
)

install(
  TARGETS slots-unittest
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/tests
)
