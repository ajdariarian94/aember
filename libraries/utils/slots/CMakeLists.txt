# -----------------------------------------------------------------------------
# Slots subcomponent (A/B system slots)
# -----------------------------------------------------------------------------

add_library(
  ${SLOTS_TARGET}
  STATIC
  src/slots.cpp
)

add_library(
  ${PROJECT_NAME}::${COMPONENT}::${SLOTS_COMPONENT}
  ALIAS
  ${SLOTS_TARGET}
)

target_include_directories(
  ${SLOTS_TARGET}
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

find_package(
  nlohmann_json
  CONFIG
  REQUIRED
)

target_link_libraries(
  ${SLOTS_TARGET}
  PUBLIC nlohmann_json::nlohmann_json
)

set_target_properties(
  ${SLOTS_TARGET}
  PROPERTIES EXPORT_NAME
             ${COMPONENT}::${SLOTS_COMPONENT}
)

# -----------------------------------------------------------------------------
# Tests
# -----------------------------------------------------------------------------

if (BUILD_TESTS)
  include(CTest)
  enable_testing()

  add_subdirectory(tests)
endif ()
