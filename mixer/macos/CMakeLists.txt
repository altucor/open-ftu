# FTU Mixer.app (SwiftUI). Built with swiftc directly, so it works with any CMake generator.
find_program(SWIFTC swiftc REQUIRED)

file(GLOB FTU_MIXER_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/FTUMixer/*.swift)
configure_file(FTUMixer/Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/Info.plist @ONLY
               FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)

set(_app "${CMAKE_BINARY_DIR}/bin/FTU Mixer.app")
set(_exe "${_app}/Contents/MacOS/FTUMixer")
set(_min "14.0")   # SwiftUI features used by the app

if(CMAKE_OSX_ARCHITECTURES)
  set(_archs ${CMAKE_OSX_ARCHITECTURES})
else()
  set(_archs ${CMAKE_HOST_SYSTEM_PROCESSOR})
endif()

set(_swiftflags "$<$<CONFIG:Debug>:-Onone>" "$<$<CONFIG:Debug>:-g>" "$<$<CONFIG:Debug>:-DDEBUG>" "$<$<NOT:$<CONFIG:Debug>>:-O>")
set(_slices)
set(_cmds)
foreach(_arch IN LISTS _archs)
  set(_slice "${CMAKE_CURRENT_BINARY_DIR}/FTUMixer-${_arch}")
  list(APPEND _slices "${_slice}")
  list(APPEND _cmds COMMAND ${SWIFTC} ${_swiftflags} -parse-as-library -target ${_arch}-apple-macos${_min}
                    -import-objc-header "${CMAKE_CURRENT_SOURCE_DIR}/FTUMixer/Bridging.h"
                    -Xcc "-I${PROJECT_SOURCE_DIR}/core/include"
                    ${FTU_MIXER_SOURCES} "$<TARGET_FILE:ftu_core>" -framework CoreAudio -o "${_slice}")
endforeach()

add_custom_command(
  OUTPUT "${_exe}"
  ${_cmds}
  COMMAND ${CMAKE_COMMAND} -E make_directory "${_app}/Contents/MacOS"
  COMMAND lipo -create ${_slices} -output "${_exe}"
  COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_BINARY_DIR}/Info.plist" "${_app}/Contents/Info.plist"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${_app}/Contents/Resources"
  COMMAND ${CMAKE_COMMAND} -E copy "${PROJECT_SOURCE_DIR}/assets/icons/AppIcon.icns" "${_app}/Contents/Resources/AppIcon.icns"
  COMMAND codesign --force --sign "${FTU_CODESIGN_IDENTITY}" "${_app}"
  DEPENDS ${FTU_MIXER_SOURCES} ftu_core "${CMAKE_CURRENT_SOURCE_DIR}/FTUMixer/Bridging.h"
          "${PROJECT_SOURCE_DIR}/core/include/ftu/mixer.h" "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
          "${PROJECT_SOURCE_DIR}/assets/icons/AppIcon.icns"
  COMMENT "Building FTU Mixer.app (${_archs})"
  COMMAND_EXPAND_LISTS
  VERBATIM)
add_custom_target(ftu_mixer_app ALL DEPENDS "${_exe}")

install(DIRECTORY "${_app}" DESTINATION ${FTU_APP_DIR} COMPONENT mixer USE_SOURCE_PERMISSIONS)
