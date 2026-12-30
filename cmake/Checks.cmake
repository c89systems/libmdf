# Suite-scoped success outputs use native timestamp dependencies. The checkout,
# configured tools and execution modes remain stable while a check owns it.
if(LIBMDF_BUILD_TESTS OR (LIBMDF_BUILD_MUSL_WORKER_TEST AND TARGET test_word_storage))
  include("${CMAKE_CURRENT_LIST_DIR}/StableInputs.cmake")
  libmdf_stable_input(CMakeCache.txt check_configuration)
  file(GLOB_RECURSE check_inputs CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.[ch]" "${CMAKE_CURRENT_SOURCE_DIR}/include/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/*.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/*.sh"
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/*" "${CMAKE_CURRENT_SOURCE_DIR}/testdata/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/lua/*" "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/*")
  list(APPEND check_inputs "${CMAKE_CURRENT_SOURCE_DIR}/Makefile"
    "${CMAKE_CURRENT_SOURCE_DIR}/.clangd"
    "${CMAKE_CURRENT_SOURCE_DIR}/README.md" "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
    "${CMAKE_CURRENT_SOURCE_DIR}/libmdf-scm-1.rockspec.in"
    "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
    "${CMAKE_CURRENT_SOURCE_DIR}/CMakePresets.json" "${check_configuration}")
  get_property(build_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  if(NOT LIBMDF_BUILD_TESTS)
    set(build_targets test_word_storage)
  endif()
  set(check_binaries)
  foreach(target IN LISTS build_targets)
    get_target_property(kind ${target} TYPE)
    if(kind MATCHES "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY)$")
      list(APPEND check_binaries "$<TARGET_FILE:${target}>")
    endif()
  endforeach()
  if(TARGET lua)
    list(APPEND check_binaries "$<TARGET_FILE:lua>" "${CMAKE_CURRENT_BINARY_DIR}/cmdf.sh")
  endif()
  if(TARGET test_public_headers)
    list(APPEND check_binaries $<TARGET_OBJECTS:test_public_headers>)
  endif()
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/inputs/native-members.txt"
    CONTENT "${check_inputs}\n${check_binaries}\n")
  list(APPEND check_inputs "${CMAKE_CURRENT_BINARY_DIR}/inputs/native-members.txt")
  set(check_suites native)
  if(LIBMDF_BUILD_TESTS)
    set(check_suites quick prerelease)
  endif()
  if(LIBMDF_BUILD_TESTS AND LIBMDF_BUILD_HOST_TESTS)
    list(APPEND check_suites memory corpus)
  endif()
  foreach(suite IN LISTS check_suites)
    if(suite STREQUAL "quick")
      set(selection -LE "memory|hardening|prerelease")
    elseif(suite STREQUAL "native")
      set(selection -LE "memory|hardening")
    else()
      set(selection -L "^${suite}$")
    endif()
    set(stamp "${CMAKE_CURRENT_BINARY_DIR}/checks/${suite}.pass")
    set(inputs ${check_inputs})
    set(binaries ${check_binaries})
    if(suite STREQUAL "memory")
      set(inputs "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Tests.cmake" "${CMAKE_CURRENT_LIST_FILE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WorkerStack.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "${check_configuration}")
      set(binaries "$<TARGET_FILE:test_public_api>" "$<TARGET_FILE:test_contracts>" "$<TARGET_FILE:test_c89>")
      if(TARGET test_word_storage)
        list(APPEND binaries "$<TARGET_FILE:test_word_storage>")
      endif()
      if(TARGET test_pager)
        list(APPEND inputs "${CMAKE_CURRENT_SOURCE_DIR}/testdata/10x.md")
        list(APPEND binaries "$<TARGET_FILE:test_pager>" "$<TARGET_FILE:test_pager_query>"
          "${LIBMDF_TEST_CMDF_FILE}")
      endif()
      if(TARGET test_lua_allocations)
        list(APPEND inputs "${CMAKE_CURRENT_SOURCE_DIR}/cmake/LuaTests.cmake"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lua_allocations.c"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/lua_ownership.lua"
          "${CMAKE_CURRENT_SOURCE_DIR}/lua/libmdf_core.c"
          "${CMAKE_CURRENT_SOURCE_DIR}/lua/libmdf.lua")
        list(APPEND binaries "$<TARGET_FILE:test_lua_allocations>" "$<TARGET_FILE:libmdf_lua_core>"
          "$<TARGET_FILE:mdf_shared>")
      endif()
    endif()
    add_custom_command(OUTPUT "${stamp}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/checks"
      COMMAND "${CMAKE_COMMAND}" -E rm -f "${stamp}"
      COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${CMAKE_CURRENT_BINARY_DIR}"
        --output-on-failure --stop-on-failure --no-tests=error -j1 ${selection}
      COMMAND "${CMAKE_COMMAND}" -E touch "${stamp}"
      DEPENDS ${inputs} ${binaries}
      VERBATIM USES_TERMINAL)
    add_custom_target(check-${suite} DEPENDS "${stamp}")
  endforeach()
  if(LIBMDF_BUILD_TESTS)
    add_custom_target(check-native)
    add_dependencies(check-native check-quick check-prerelease)
  endif()
endif()
