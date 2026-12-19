# `cmake --build <dir> --target installer` -> open-ftu-<version>-<commit>.pkg and .dmg in <dir>/dist
add_custom_target(installer
  COMMAND ${CMAKE_COMMAND} -E env FTU_VERSION=${PROJECT_VERSION} FTU_VERSION_FULL=${FTU_VERSION_FULL} FTU_VERSION_FILE=${FTU_VERSION_FILE} FTU_BUNDLE_ID_PREFIX=${FTU_BUNDLE_ID_PREFIX}
          bash ${CMAKE_CURRENT_SOURCE_DIR}/build-installer.sh ${CMAKE_BINARY_DIR} ${CMAKE_BINARY_DIR}/dist
  USES_TERMINAL
  COMMENT "Building the macOS installer")
foreach(t FTUltraDriver ftu-ctl ftu-probe ftu-loopback ftu_mixer_app)
  if(TARGET ${t})
    add_dependencies(installer ${t})
  endif()
endforeach()
install(PROGRAMS ${CMAKE_CURRENT_SOURCE_DIR}/scripts/uninstall.sh DESTINATION ${FTU_SHARE_DIR} COMPONENT tools)
