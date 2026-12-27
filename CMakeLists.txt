cmake_minimum_required(VERSION 3.19.5)

set(CMAKE_EXPORT_COMPILE_COMMANDS
    ON
)

# ##############################################################################
#
# Project definition
#
# ##############################################################################
project(
  aember
  VERSION 0.15.0
  HOMEPAGE_URL "https://github.com/ajdariarian94/aember.git"
  DESCRIPTION "aember: PID 1, its libraries and services"
  LANGUAGES C
            CXX
)

# ##############################################################################
#
# Subprojects
#
# ##############################################################################
option(
  AEMBER_WERROR
  "Treat aember's compiler warnings as errors"
  ON
)

# One CMake project: the libraries, the aember executable and the services are
# subdirectories (they used to be three ExternalProjects, each configured and
# installed on every build). They keep their own project() and install rules, so
# the installed tree (bin/, services/, lib/cmake/aember-libs) is the same; the
# consumers' find_package(aember-libs) resolves to the targets defined here (an
# empty package config in CMake's redirect directory), and the aember-libs::...
# names are the libraries' ALIAS targets.
set(VERSION
    ${PROJECT_VERSION}
)
file(
  WRITE
  ${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/aember-libs-config.cmake
  "# aember-libs: defined in this build (top-level CMakeLists.txt)\n"
)
add_subdirectory(libraries)
add_subdirectory(executables)

# Services: programs PID 1 starts from services.json (aember-netd,
# aember-containerd, ...). Every directory under services/ with a CMakeLists.txt
# is one; see services/README.md to add your own.
add_subdirectory(services)
