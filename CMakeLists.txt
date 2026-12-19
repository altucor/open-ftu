cmake_minimum_required(VERSION 3.21)

# Version: SemVer x.y.z, set from the git tag in CI (-DFTU_VERSION=1.2.3), otherwise this default.
# Every binary, the app and the installer also carry the short commit hash as SemVer build
# metadata: FTU_VERSION_FULL = 1.0.0+abc1234 (+dirty when built with uncommitted changes).
# Not a cache entry, so a version bump here reaches existing build folders too.
if(NOT FTU_VERSION)
  set(FTU_VERSION "1.0.2")
endif()
set(FTU_BUILD_NUMBER "1" CACHE STRING "Build number for bundle versions")
project(open-ftu VERSION ${FTU_VERSION} LANGUAGES C)
include(cmake/FtuVersion.cmake)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Debug or Release" FORCE)
endif()

if(APPLE)
  if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS" FORCE)
  endif()
  option(FTU_UNIVERSAL "Build universal (arm64 + x86_64) binaries" OFF)
  if(FTU_UNIVERSAL AND NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "" FORCE)
  endif()
  # `sudo cmake --install build/release` installs to the real system locations.
  if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "/" CACHE PATH "Install root" FORCE)
  endif()
endif()

set(FTU_BUNDLE_ID_PREFIX "org.openftu" CACHE STRING "Reverse-DNS prefix for bundle identifiers")
set(FTU_CODESIGN_IDENTITY "-" CACHE STRING "codesign identity ('-' = ad-hoc)")

option(FTU_BUILD_TESTS "Build unit tests" ON)
option(FTU_BUILD_MIXER "Build the FTU Mixer app (macOS, needs swiftc)" ${APPLE})
set(FTU_USB_BACKEND "auto" CACHE STRING "USB engine backend: auto, darwin (IOKit) or libusb")

if(MSVC)
  set(FTU_WARNINGS /W4)
else()
  set(FTU_WARNINGS -Wall -Wextra)
endif()

include(cmake/FtuHelpers.cmake)

add_subdirectory(core)         # portable protocol + mixer model
add_subdirectory(usb)          # user-space USB engine (per-OS backends)
if(APPLE)
  add_subdirectory(driver/macos)
  if(FTU_BUILD_MIXER)
    add_subdirectory(mixer/macos)
  endif()
endif()
add_subdirectory(tools)

if(FTU_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(APPLE)
  add_subdirectory(installer/macos)
endif()

message(STATUS "open-ftu ${FTU_VERSION_FULL} (${CMAKE_BUILD_TYPE}) usb backend: ${FTU_USB_BACKEND_RESOLVED}")
