# Short commit hash -> FTU_GIT_HASH, FTU_VERSION_FULL ("1.0.0+abc1234").
# Re-runs configure when HEAD moves, so a new commit gets a new version string.
set(FTU_GIT_HASH "" CACHE STRING "Commit hash to embed (empty = ask git)")
set(_hash "${FTU_GIT_HASH}")
find_package(Git QUIET)
if(NOT _hash AND GIT_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
                  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE _hash
                  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=no
                  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE _dirty
                  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(_hash AND _dirty)
    string(APPEND _hash ".dirty")
  endif()
  # Reconfigure when the checked-out commit changes.
  set(_head "${PROJECT_SOURCE_DIR}/.git/HEAD")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_head}")
  file(READ "${_head}" _ref)
  if(_ref MATCHES "^ref: ([^\n]+)")
    set(_reffile "${PROJECT_SOURCE_DIR}/.git/${CMAKE_MATCH_1}")
    if(EXISTS "${_reffile}")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_reffile}")
    endif()
  endif()
endif()
if(NOT _hash)
  set(_hash "unknown")
endif()
set(FTU_GIT_HASH_RESOLVED "${_hash}")
set(FTU_VERSION_FULL "${PROJECT_VERSION}+${_hash}")
# For file names (no '+', which some download sites rewrite): 1.0.0-abc1234
set(FTU_VERSION_FILE "${PROJECT_VERSION}-${_hash}")
