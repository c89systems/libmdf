include_guard(GLOBAL)

# CMake rewrites some generated control files on no-op configuration. Native
# snapshots preserve content-stable prerequisites for checks and packaging.
function(libmdf_stable_input name output)
  set(snapshot "${CMAKE_CURRENT_BINARY_DIR}/inputs/${name}")
  set(cache_input OFF)
  if(name STREQUAL "CMakeCache.txt")
    set(cache_input ON)
  endif()
  if(NOT TARGET libmdf-input-${name})
    add_custom_command(OUTPUT "${snapshot}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/inputs"
      COMMAND "${CMAKE_COMMAND}" "-DINPUT=${CMAKE_CURRENT_BINARY_DIR}/${name}" "-DOUTPUT=${snapshot}"
        "-DCACHE_INPUT=${cache_input}" -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/CopyStableInput.cmake"
      DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${name}" "${CMAKE_CURRENT_FUNCTION_LIST_FILE}"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/CopyStableInput.cmake"
      VERBATIM)
    add_custom_target(libmdf-input-${name} DEPENDS "${snapshot}")
  endif()
  set(${output} "${snapshot}" PARENT_SCOPE)
endfunction()
