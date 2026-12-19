# Install layout. Relative to CMAKE_INSTALL_PREFIX, which is "/" by default on macOS,
# and the per-component staging root when the installer is built.
set(FTU_HAL_DIR "Library/Audio/Plug-Ins/HAL" CACHE STRING "HAL plug-in install dir")
set(FTU_APP_DIR "Applications" CACHE STRING "App install dir")
set(FTU_BIN_DIR "usr/local/bin" CACHE STRING "Command-line tools install dir")
set(FTU_SHARE_DIR "usr/local/share/open-ftu" CACHE STRING "Support files install dir")

# Version and debug/release flags for every target of ours.
function(ftu_target_defaults target)
  target_compile_options(${target} PRIVATE ${FTU_WARNINGS})
  target_compile_definitions(${target} PRIVATE FTU_VERSION="${FTU_VERSION_FULL}" $<$<CONFIG:Debug>:FTU_DEBUG=1>)
endfunction()

# Signs a target after it is built (ad-hoc unless FTU_CODESIGN_IDENTITY is set). Code on Apple
# Silicon must be signed, and the audio service refuses unsigned plug-ins.
function(ftu_codesign target)
  if(APPLE)
    set(opts --force --sign "${FTU_CODESIGN_IDENTITY}")
    if(NOT FTU_CODESIGN_IDENTITY STREQUAL "-")
      list(APPEND opts --options runtime --timestamp)
    endif()
    get_target_property(_bundle ${target} BUNDLE)
    if(_bundle)
      set(_path "$<TARGET_BUNDLE_DIR:${target}>")
    else()
      set(_path "$<TARGET_FILE:${target}>")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD COMMAND codesign ${opts} "${_path}" VERBATIM)
  endif()
endfunction()
