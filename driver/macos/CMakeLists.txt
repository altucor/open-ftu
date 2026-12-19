# Core Audio HAL plug-in (AudioServerPlugIn) -> FTUltraDriver.driver

# CF property-list form of the mixer state: shared by the driver and the macOS tools.
add_library(ftu_mixer_plist STATIC mixer_plist.c)
target_include_directories(ftu_mixer_plist PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ftu_mixer_plist PUBLIC ftu_core "-framework CoreFoundation")
ftu_target_defaults(ftu_mixer_plist)

# World-readable whatever the source file's mode: the audio service reads it as another user.
configure_file(Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/Info.plist @ONLY
               FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
# A new Info.plist (version change) must rebuild and re-sign the bundle, or its seal breaks.
set_property(SOURCE FTUltraDriver.c APPEND PROPERTY OBJECT_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/Info.plist)

set(_icon "${PROJECT_SOURCE_DIR}/assets/icons/AppIcon.icns")
add_library(FTUltraDriver MODULE FTUltraDriver.c)
set_target_properties(FTUltraDriver PROPERTIES
  BUNDLE TRUE
  BUNDLE_EXTENSION driver
  MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_BINARY_DIR}/Info.plist
  OUTPUT_NAME FTUltraDriver
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
target_compile_definitions(FTUltraDriver PRIVATE FTU_LOG_SUBSYSTEM="${FTU_BUNDLE_ID_PREFIX}.driver")
target_link_libraries(FTUltraDriver PRIVATE ftu_usb ftu_mixer_plist "-framework CoreAudio" "-framework CoreFoundation")
ftu_target_defaults(FTUltraDriver)
target_compile_options(FTUltraDriver PRIVATE -Wno-unused-parameter)
# The icon is copied here, before signing (a resource added after codesign breaks the seal).
add_custom_command(TARGET FTUltraDriver POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_CONTENT_DIR:FTUltraDriver>/Resources"
  COMMAND ${CMAKE_COMMAND} -E copy "${_icon}" "$<TARGET_BUNDLE_CONTENT_DIR:FTUltraDriver>/Resources/AppIcon.icns"
  VERBATIM)
# The audio service runs as another user: every file in the bundle must be world-readable.
add_custom_command(TARGET FTUltraDriver POST_BUILD COMMAND chmod -R a+rX "$<TARGET_BUNDLE_DIR:FTUltraDriver>" VERBATIM)
ftu_codesign(FTUltraDriver)

install(TARGETS FTUltraDriver LIBRARY DESTINATION ${FTU_HAL_DIR} COMPONENT driver)
