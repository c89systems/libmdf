if(LIBMDF_BUILD_TESTS AND CMAKE_BUILD_TYPE STREQUAL "Debug"
   AND LIBMDF_BOOTLIN_TARGET STREQUAL "x86_64-linux-gnu"
   AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "x86_64")
  add_executable(test_worker_stack tests/test_worker_stack.c)
  libmdf_configure_c89_target(test_worker_stack)
  libmdf_configure_development_runtime(test_worker_stack)
  add_test(NAME worker_stack COMMAND test_worker_stack)
  set_tests_properties(worker_stack PROPERTIES LABELS "unit;runtime" TIMEOUT 10)

  add_library(libmdf_test_stack OBJECT tests/worker_stack_setup.c)
  libmdf_configure_c89_target(libmdf_test_stack)
  get_property(programs GLOBAL PROPERTY LIBMDF_BOOTLIN_DEVELOPMENT_TARGETS)
  if(TARGET cmdf AND LIBMDF_CMDF_STATIC_RUNTIME)
    list(APPEND programs cmdf)
  endif()
  foreach(program IN LISTS programs)
    target_link_libraries(${program} PRIVATE libmdf_test_stack Threads::Threads)
  endforeach()
  get_property(tests DIRECTORY PROPERTY TESTS)
  foreach(test IN LISTS tests)
    get_test_property(${test} LABELS labels)
    if(NOT "host" IN_LIST labels)
      set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "LIBMDF_TEST_WORKER_STACK=set:1"
        "GLIBC_TUNABLES=set:glibc.pthread.stack_cache_size=0")
    endif()
  endforeach()
endif()

option(LIBMDF_BUILD_MUSL_WORKER_TEST "Enable the focused worker test in the native musl Release build" OFF)
if(NOT LIBMDF_BUILD_TESTS AND LIBMDF_BUILD_STATIC AND CMAKE_BUILD_TYPE STREQUAL "Release"
   AND LIBMDF_BOOTLIN_TARGET STREQUAL "x86_64-linux-musl"
   AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "x86_64")
  # Regenerate an empty CTest inventory when an ordinary build follows test-musl.
  enable_testing()
  if(LIBMDF_BUILD_MUSL_WORKER_TEST)
    libmdf_add_word_storage_test()
  endif()
endif()
