# aember-updated: system updates on A/B slots (doc/system-updates.md).

find_package(
  aember-libs
  REQUIRED
  COMPONENTS utils
)

aember_service(
  aember-updated
  MAIN
  src/main.cpp
  SOURCES
  src/updated.cpp
  LIBRARIES
  aember-libs::utils::ipc
  aember-libs::utils::logging
  aember-libs::utils::package
  aember-libs::utils::slots
  nlohmann_json::nlohmann_json
)

if (BUILD_TESTS)
  add_subdirectory(tests)
endif ()
