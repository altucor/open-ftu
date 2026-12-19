function(ftu_test name)
  add_executable(${name} ${name}.c)
  target_link_libraries(${name} PRIVATE ${ARGN})
  ftu_target_defaults(${name})
  if(NOT MSVC)
    target_link_libraries(${name} PRIVATE m)
  endif()
  add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endfunction()

ftu_test(test_protocol ftu_core)
ftu_test(test_mixer ftu_core)
ftu_test(test_ftuctl ftuctl_commands)
ftu_test(test_loopback_analysis ftu_loopback_analysis)
if(APPLE)
  ftu_test(test_mixer_plist ftu_mixer_plist)
endif()

# Swift side of the preset format (the mixer app's codec over the shared C one).
if(APPLE AND TARGET ftu_mixer_app)
  set(_m ${PROJECT_SOURCE_DIR}/mixer/macos/FTUMixer)
  set(_exe ${CMAKE_CURRENT_BINARY_DIR}/test_presets)
  add_custom_command(OUTPUT ${_exe}
    COMMAND ${SWIFTC} -parse-as-library -import-objc-header ${_m}/Bridging.h -Xcc -I${PROJECT_SOURCE_DIR}/core/include
            ${_m}/Presets.swift ${_m}/MixerModel.swift ${_m}/DeviceLink.swift
            ${CMAKE_CURRENT_SOURCE_DIR}/test_presets.swift $<TARGET_FILE:ftu_core> -framework CoreAudio -o ${_exe}
    DEPENDS ftu_core ${_m}/Presets.swift ${_m}/MixerModel.swift ${_m}/DeviceLink.swift ${_m}/Bridging.h test_presets.swift
    COMMENT "Building test_presets (Swift)" VERBATIM)
  add_custom_target(test_presets_build ALL DEPENDS ${_exe})
  add_test(NAME test_presets COMMAND ${_exe})
endif()
