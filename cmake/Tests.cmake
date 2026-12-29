function(libmdf_add_word_storage_test)
  find_package(Threads REQUIRED)
  add_executable(test_word_storage tests/test_word_storage.c)
  target_include_directories(test_word_storage PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(test_word_storage PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_internal_test> Threads::Threads)
  libmdf_configure_c89_target(test_word_storage)
  target_compile_definitions(test_word_storage PRIVATE _POSIX_C_SOURCE=200809L)
  if(APPLE)
    target_compile_definitions(test_word_storage PRIVATE _DARWIN_C_SOURCE)
  endif()
  libmdf_configure_development_runtime(test_word_storage)
  add_test(NAME word_storage COMMAND test_word_storage)
  set_tests_properties(word_storage PROPERTIES LABELS "unit;streaming;storage" TIMEOUT 30)
  if(APPLE AND CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    # The full-capacity cases exercise one-byte file caches. Allow for the
    # cost of millions of file operations on Intel macOS diagnostic runners.
    set_tests_properties(word_storage PROPERTIES TIMEOUT 90)
  endif()
endfunction()

if(LIBMDF_BUILD_TESTS)
  enable_testing()
  add_test(NAME documentation_links COMMAND "${CMAKE_COMMAND}"
    "-DDOCUMENT_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckDocumentation.cmake")
  set_tests_properties(documentation_links PROPERTIES LABELS "host;documentation" TIMEOUT 10)
  add_executable(benchmark_command benchmarks/command.c)
  target_compile_definitions(benchmark_command PRIVATE _POSIX_C_SOURCE=200809L)
  libmdf_configure_c89_target(benchmark_command)
  libmdf_configure_development_runtime(benchmark_command)
  add_test(NAME benchmark_gate COMMAND "${CMAKE_COMMAND}"
    "-DCOMPARATOR=$<TARGET_FILE:benchmark_command>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_benchmark_gate.cmake")
  set_tests_properties(benchmark_gate PROPERTIES LABELS "unit;performance" TIMEOUT 10)

  add_executable(test_internal_api tests/test_api.c)
  target_include_directories(test_internal_api PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  if(LIBMDF_BUILD_STATIC)
    target_link_libraries(test_internal_api PRIVATE mdf_static)
  else()
    # Internal API tests intentionally exercise parser entry points that are
    # not part of the shared-library ABI. Keep their implementation private
    # rather than weakening the shared export policy for test-only linkage.
    add_library(mdf_internal_test STATIC EXCLUDE_FROM_ALL ${LIBMDF_SOURCES})
    libmdf_target_defaults(mdf_internal_test)
    target_link_libraries(test_internal_api PRIVATE mdf_internal_test)
  endif()
  libmdf_configure_c89_target(test_internal_api)
  libmdf_configure_development_runtime(test_internal_api)
  add_test(NAME test_internal_api COMMAND test_internal_api)
  set_tests_properties(test_internal_api PROPERTIES
    LABELS "unit;internal"
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

  add_executable(test_public_api tests/test_public_api.c)
  libmdf_configure_c89_target(test_public_api)
  target_compile_definitions(test_public_api PRIVATE _POSIX_C_SOURCE=200809L)
  target_include_directories(test_public_api PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(test_public_api PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
  libmdf_configure_development_runtime(test_public_api)
  add_test(NAME test_public_api COMMAND test_public_api)
  set_tests_properties(test_public_api PROPERTIES LABELS "unit;api" TIMEOUT 10)

  foreach(kind static shared)
    if(TARGET mdf_${kind})
      add_executable(test_theme_palette_${kind} tests/test_theme_palette.c)
      libmdf_configure_c89_target(test_theme_palette_${kind})
      target_link_libraries(test_theme_palette_${kind} PRIVATE mdf_${kind})
      libmdf_configure_development_runtime(test_theme_palette_${kind})
      add_test(NAME theme_palette_${kind} COMMAND test_theme_palette_${kind})
      set_tests_properties(theme_palette_${kind} PROPERTIES LABELS "unit;api" TIMEOUT 10
        ENVIRONMENT "NO_COLOR=1;TERM=dumb")
    endif()
  endforeach()

  if(CMAKE_CURRENT_BINARY_DIR STREQUAL "${CMAKE_CURRENT_SOURCE_DIR}/build/debug")
    # Give public headers exact C89 commands, including when host/Lua checks are
    # disabled, instead of borrowing an unrelated source's inferred includes.
    set(public_headers "${CMAKE_CURRENT_SOURCE_DIR}/include/libmdf.h"
      "${LIBMDF_GENERATED_INCLUDE_DIR}/libmdf/mdf.h")
    set_source_files_properties(${public_headers} PROPERTIES LANGUAGE C)
    add_library(test_public_headers OBJECT ${public_headers})
    target_link_libraries(test_public_headers PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
    libmdf_configure_c89_target(test_public_headers)
    if(LIBMDF_BUILD_HOST_TESTS)
      find_program(LIBMDF_CLANGD clangd REQUIRED)
      # A compact implementation verifies the same C89 target and generated
      # headers without clangd's per-token feature tests over a 4000-line file.
      set(editor_sources src/word_storage.c include/libmdf.h build/debug/generated/include/libmdf/mdf.h)
      if(LIBMDF_BUILD_LUA_TESTS)
        list(APPEND editor_sources lua/libmdf_core.c)
      endif()
      add_test(NAME editor_clangd COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_clangd.sh"
        "${LIBMDF_CLANGD}" ${editor_sources})
      set_tests_properties(editor_clangd PROPERTIES LABELS "host;editor;lifecycle" TIMEOUT 120)
    endif()
  endif()

  add_executable(test_c89 tests/test_c89.c)
  libmdf_configure_c89_target(test_c89)
  target_link_libraries(test_c89 PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
  libmdf_configure_development_runtime(test_c89)
  add_test(NAME test_c89 COMMAND test_c89)
  set_tests_properties(test_c89 PROPERTIES LABELS "unit;api;html" TIMEOUT 10)
  if(TARGET cmdf)
    add_test(NAME c89_cli COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_c89_cli.sh"
      "${LIBMDF_TEST_CMDF_FILE}" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    set_tests_properties(c89_cli PROPERTIES LABELS "integration;html" TIMEOUT 15)
  endif()

  add_executable(test_contracts tests/test_contracts.c)
  target_include_directories(test_contracts PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(test_contracts PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
  libmdf_configure_c89_target(test_contracts)
  libmdf_configure_development_runtime(test_contracts)
  add_test(NAME test_contracts COMMAND test_contracts)
  set_tests_properties(test_contracts PROPERTIES LABELS "unit;streaming;api;golden" TIMEOUT 10)
  add_test(NAME wrap_progress COMMAND test_contracts --wrap-progress)
  set_tests_properties(wrap_progress PROPERTIES LABELS "unit;streaming;api" TIMEOUT 30)

  libmdf_add_word_storage_test()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"
     AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "x86_64")
    enable_language(CXX)
    foreach(kind static shared)
      if(TARGET mdf_${kind})
        add_executable(test_theme_palette_cpp_${kind} tests/test_theme_palette.cpp)
        set_target_properties(test_theme_palette_cpp_${kind} PROPERTIES
          CXX_STANDARD 98 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        target_compile_options(test_theme_palette_cpp_${kind} PRIVATE
          -pedantic-errors -Wall -Wextra -Werror)
        target_link_libraries(test_theme_palette_cpp_${kind} PRIVATE mdf_${kind})
        libmdf_configure_development_runtime(test_theme_palette_cpp_${kind})
        add_test(NAME theme_palette_cpp_${kind} COMMAND test_theme_palette_cpp_${kind})
        set_tests_properties(theme_palette_cpp_${kind} PROPERTIES LABELS "unit;api" TIMEOUT 15)
      endif()
    endforeach()
    find_program(LIBMDF_VALGRIND valgrind REQUIRED)
    add_test(NAME memory_word_storage COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --track-origins=yes --error-exitcode=1
      "$<TARGET_FILE:test_word_storage>" --memory)
    set_tests_properties(memory_word_storage PROPERTIES LABELS "memory;storage" TIMEOUT 120)
    foreach(check public_api contracts c89)
      set(memory_args)
      if(check STREQUAL "contracts" OR check STREQUAL "public_api")
        set(memory_args --memory)
      endif()
      add_test(NAME memory_${check} COMMAND "${LIBMDF_VALGRIND}"
        --leak-check=full --show-leak-kinds=all --track-origins=yes --error-exitcode=1
        "$<TARGET_FILE:test_${check}>" ${memory_args})
      set_tests_properties(memory_${check} PROPERTIES LABELS "memory" TIMEOUT 120)
    endforeach()
  endif()

  add_executable(test_zero_ansi tests/test_zero_ansi.c)
  target_include_directories(test_zero_ansi PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(test_zero_ansi PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
  target_compile_definitions(test_zero_ansi PRIVATE _XOPEN_SOURCE=600)
  libmdf_configure_c89_target(test_zero_ansi)
  libmdf_configure_development_runtime(test_zero_ansi)
  add_test(NAME test_zero_ansi COMMAND test_zero_ansi)
  set_tests_properties(test_zero_ansi PROPERTIES LABELS "unit;streaming;api" TIMEOUT 10)

  add_executable(incremental_decision_parity tests/incremental_decision_parity.c)
  libmdf_configure_c89_target(incremental_decision_parity)
  target_include_directories(incremental_decision_parity PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(incremental_decision_parity PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
  libmdf_configure_development_runtime(incremental_decision_parity)
  add_test(NAME incremental_decision_goldens
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_incremental_decision_goldens.sh
            $<TARGET_FILE:incremental_decision_parity>)
  set_tests_properties(incremental_decision_goldens PROPERTIES
    LABELS "integration;streaming;api;golden"
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

  file(GLOB_RECURSE render_corpus CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/testdata/*.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/parity-inline-code-regressions/*.md")
  add_test(NAME render_corpus COMMAND incremental_decision_parity --corpus ${render_corpus})
  set_tests_properties(render_corpus PROPERTIES LABELS "integration;streaming;api" TIMEOUT 60)
  if(LIBMDF_BUILD_HOST_TESTS)
    add_test(NAME render_corpus_extended COMMAND incremental_decision_parity --extended ${render_corpus})
    set_tests_properties(render_corpus_extended PROPERTIES LABELS "hardening;corpus;streaming" TIMEOUT 480)
  endif()

  add_executable(golden_render tests/golden_render.c)
  libmdf_configure_c89_target(golden_render)
  target_include_directories(golden_render PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(golden_render PRIVATE $<IF:$<BOOL:${LIBMDF_BUILD_STATIC}>,mdf_static,mdf_shared>)
  libmdf_configure_development_runtime(golden_render)
  add_test(NAME libmdf_goldens
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_libmdf_goldens.sh
            $<TARGET_FILE:golden_render>)
  set_tests_properties(libmdf_goldens PROPERTIES
    LABELS "integration;api;golden"
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

  if(TARGET cmdf)
    add_test(NAME narrow_quote_url_streaming
      COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_narrow_quote_url_streaming.sh
              $<TARGET_FILE:golden_render>
              $<TARGET_FILE:incremental_decision_parity>
              ${LIBMDF_TEST_CMDF_FILE} $<TARGET_FILE:test_destination_policy>)
    set_tests_properties(narrow_quote_url_streaming PROPERTIES
      LABELS "integration;streaming;api;cli;golden"
      TIMEOUT 20
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    add_test(NAME pending_emphasis_wrap_streaming
      COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pending_emphasis_wrap_streaming.sh
              $<TARGET_FILE:golden_render>
              $<TARGET_FILE:incremental_decision_parity>
              ${LIBMDF_TEST_CMDF_FILE})
    set_tests_properties(pending_emphasis_wrap_streaming PROPERTIES
      LABELS "integration;streaming;api;cli;golden"
      TIMEOUT 20
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    add_executable(test_destination_policy tests/test_destination_policy.c)
    libmdf_configure_c89_target(test_destination_policy)
    target_compile_definitions(test_destination_policy PRIVATE _XOPEN_SOURCE=700)
    if(APPLE)
      target_compile_definitions(test_destination_policy PRIVATE _DARWIN_C_SOURCE)
    endif()
    libmdf_configure_development_runtime(test_destination_policy)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    add_test(NAME cmdf_zero_ansi
      COMMAND test_destination_policy ${LIBMDF_TEST_CMDF_FILE} "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    set_tests_properties(cmdf_zero_ansi PROPERTIES LABELS "integration;cli;streaming" TIMEOUT 30)

    add_executable(test_cmdf tests/test_cmdf.c)
    libmdf_configure_c89_target(test_cmdf)
    target_compile_definitions(test_cmdf PRIVATE _POSIX_C_SOURCE=200809L)
    libmdf_configure_development_runtime(test_cmdf)
    add_test(NAME test_cmdf COMMAND test_cmdf ${LIBMDF_TEST_CMDF_FILE})
    set_tests_properties(test_cmdf PROPERTIES LABELS "integration;cli" TIMEOUT 30)

    # Keep the pager fault injector in a private test library so default
    # test-enabled builds never add it to installable static/shared targets.
    add_library(mdf_pager_test STATIC EXCLUDE_FROM_ALL ${LIBMDF_SOURCES})
    libmdf_target_defaults(mdf_pager_test)
    target_compile_definitions(mdf_pager_test PRIVATE LIBMDF_PAGER_TESTING)

    add_executable(test_pager tests/test_pager.c)
    libmdf_configure_development_runtime(test_pager)
    libmdf_configure_c89_target(test_pager)
    target_compile_definitions(test_pager PRIVATE _POSIX_C_SOURCE=200809L LIBMDF_PAGER_TESTING)
    # Darwin places terminal resize signals and anonymous-mapping aliases
    # behind its extension feature selector. The PTY integration test uses
    # those native terminal interfaces on that target.
    if(APPLE)
      target_compile_definitions(test_pager PRIVATE _DARWIN_C_SOURCE)
    endif()
    target_include_directories(test_pager PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_pager PRIVATE mdf_pager_test)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_link_libraries(test_pager PRIVATE util)
    endif()
    add_test(NAME test_pager COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE})
    # The terminal pager runs after forkpty. Keep this integration test separate
    # from the normal unit suite so it can retain a focused timeout and label.
    set_tests_properties(test_pager PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 30)
    add_test(NAME test_pager_large_files COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --large-files)
    set_tests_properties(test_pager_large_files PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 45)
    add_test(NAME test_pager_cached_resize COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --cached-resize)
    set_tests_properties(test_pager_cached_resize PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 60)
    add_test(NAME test_pager_resize_ranks COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --resize-ranks)
    set_tests_properties(test_pager_resize_ranks PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 45)
    add_test(NAME test_pager_resize_expansion COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --resize-expansion)
    set_tests_properties(test_pager_resize_expansion PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 60)
    add_test(NAME memory_pager_resize_expansion COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --resize-expansion-memory)
    set_tests_properties(memory_pager_resize_expansion PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 90)
    foreach(scenario repeated_resize evicted_resize sparse_read_ahead)
      string(REPLACE "_" "-" argument "${scenario}")
      add_test(NAME test_pager_${scenario} COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --${argument})
      set_tests_properties(test_pager_${scenario} PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 60)
      add_test(NAME memory_pager_${scenario} COMMAND "${LIBMDF_VALGRIND}"
        --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
        --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --${argument}-memory)
      set_tests_properties(memory_pager_${scenario} PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 90)
    endforeach()
    add_test(NAME memory_pager_resize_ranks COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --resize-ranks-memory)
    set_tests_properties(memory_pager_resize_ranks PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 90)
    add_test(NAME test_pager_preload COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --preload)
    set_tests_properties(test_pager_preload PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 45)
    add_test(NAME test_pager_table_paging COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --table-paging)
    set_tests_properties(test_pager_table_paging PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 30)
    add_test(NAME memory_pager_cached_resize COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --cached-resize-memory)
    set_tests_properties(memory_pager_cached_resize PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 120)
    add_test(NAME memory_pager_preload COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --preload-memory)
    set_tests_properties(memory_pager_preload PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 90)
    add_test(NAME test_pager_row_bytes COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --row-bytes)
    set_tests_properties(test_pager_row_bytes PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 30)
    add_test(NAME memory_pager_row_bytes COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --row-bytes-memory)
    set_tests_properties(memory_pager_row_bytes PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 60)
    add_test(NAME test_pager_large_matches COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --large-matches)
    set_tests_properties(test_pager_large_matches PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 45)
    add_test(NAME memory_pager_large_matches COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --large-matches-memory)
    set_tests_properties(memory_pager_large_matches PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 90)
    add_test(NAME test_pager_cache_growth COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --cache-growth)
    set_tests_properties(test_pager_cache_growth PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 30)
    add_test(NAME memory_pager_cache_growth COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --cache-growth-memory)
    set_tests_properties(memory_pager_cache_growth PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 60)
    add_test(NAME test_pager_search_origin COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --search-origin)
    set_tests_properties(test_pager_search_origin PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 45)
    add_test(NAME memory_pager_search_origin COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --search-origin-memory)
    set_tests_properties(memory_pager_search_origin PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 60)
    add_test(NAME test_pager_search_wrap COMMAND test_pager ${LIBMDF_TEST_CMDF_FILE} --search-wrap
      "${CMAKE_CURRENT_SOURCE_DIR}/testdata/10x.md")
    set_tests_properties(test_pager_search_wrap PROPERTIES LABELS "integration;cli;pager;forkpty" TIMEOUT 45)
    add_test(NAME memory_pager COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --features)
    set_tests_properties(memory_pager PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 120)
    add_test(NAME memory_pager_large_files COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --large-files-memory)
    set_tests_properties(memory_pager_large_files PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 120)
    add_test(NAME memory_pager_search_wrap COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager> ${LIBMDF_TEST_CMDF_FILE} --search-wrap-memory
      "${CMAKE_CURRENT_SOURCE_DIR}/testdata/10x.md")
    set_tests_properties(memory_pager_search_wrap PROPERTIES LABELS "memory;pager;forkpty" TIMEOUT 120)

    add_executable(test_pager_query tests/test_pager_query.c)
    libmdf_configure_development_runtime(test_pager_query)
    libmdf_configure_c89_target(test_pager_query)
    target_include_directories(test_pager_query PRIVATE "${LIBMDF_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_pager_query PRIVATE mdf_pager_test)
    add_test(NAME test_pager_query COMMAND test_pager_query)
    set_tests_properties(test_pager_query PROPERTIES LABELS "unit;pager" TIMEOUT 15)
    add_test(NAME memory_pager_query COMMAND "${LIBMDF_VALGRIND}"
      --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect
      --error-exitcode=1 $<TARGET_FILE:test_pager_query>)
    set_tests_properties(memory_pager_query PROPERTIES LABELS "memory;pager" TIMEOUT 60)

    add_test(NAME chart_corpus
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_chart_corpus.sh
              ${LIBMDF_TEST_CMDF_FILE}
              ${CMAKE_CURRENT_SOURCE_DIR}/testdata/chart-corpus)
    set_tests_properties(chart_corpus PROPERTIES
      LABELS "integration;cli;charts"
      TIMEOUT 20
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    add_test(NAME cmdf_goldens
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cmdf_goldens.sh
              ${LIBMDF_TEST_CMDF_FILE})
    set_tests_properties(cmdf_goldens PROPERTIES
      LABELS "integration;cli;golden"
      TIMEOUT 30
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    add_test(NAME cmdf_incremental
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cmdf_incremental.sh
              ${LIBMDF_TEST_CMDF_FILE})
    set_tests_properties(cmdf_incremental PROPERTIES
      LABELS "integration;cli;streaming;golden"
      TIMEOUT 30
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  endif()

  foreach(LIBMDF_PRODUCTION_TARGET IN LISTS LIBMDF_EXPORT_TARGETS)
    add_test(NAME ${LIBMDF_PRODUCTION_TARGET}_excludes_pager_test_hook
      COMMAND ${CMAKE_COMMAND}
              -DNM=${CMAKE_NM}
              -DLIBRARY=$<TARGET_FILE:${LIBMDF_PRODUCTION_TARGET}>
              -DSYMBOL=mdf_pager_test_
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/assert_symbol_absent.cmake)
    set_tests_properties(${LIBMDF_PRODUCTION_TARGET}_excludes_pager_test_hook PROPERTIES
      LABELS "unit;api"
      TIMEOUT 10)
  endforeach()

  if(TARGET mdf_shared AND UNIX AND NOT APPLE)
    add_test(NAME mdf_shared_exports
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_shared_exports.sh
              ${CMAKE_NM}
              $<TARGET_FILE:mdf_shared>)
    set_tests_properties(mdf_shared_exports PROPERTIES
      LABELS "unit;api;abi"
      TIMEOUT 10)
  endif()

  add_test(NAME header_self_sufficient
    COMMAND ${CMAKE_C_COMPILER} -std=c89 -I${LIBMDF_GENERATED_INCLUDE_DIR} -I${CMAKE_CURRENT_SOURCE_DIR}/include -c ${CMAKE_CURRENT_SOURCE_DIR}/tests/header_self_sufficient.c -o ${CMAKE_CURRENT_BINARY_DIR}/header_self_sufficient.o)
  set_tests_properties(header_self_sufficient PROPERTIES LABELS "host;unit;api" TIMEOUT 10)

  add_test(NAME source_header_self_sufficient
    COMMAND ${CMAKE_C_COMPILER} -std=c89 -I${CMAKE_CURRENT_SOURCE_DIR}/include -c ${CMAKE_CURRENT_SOURCE_DIR}/tests/header_self_sufficient.c -o ${CMAKE_CURRENT_BINARY_DIR}/source_header_self_sufficient.o)
  set_tests_properties(source_header_self_sufficient PROPERTIES LABELS "host;unit;api" TIMEOUT 10)

  add_test(NAME public_header_documentation_sync
    COMMAND ${CMAKE_COMMAND}
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -DGENERATED_INCLUDE_DIR=${LIBMDF_GENERATED_INCLUDE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/assert_public_header_sync.cmake)
  set_tests_properties(public_header_documentation_sync PROPERTIES LABELS "unit;api;documentation" TIMEOUT 10)

  get_property(LIBMDF_BOOTLIN_DEVELOPMENT_TARGETS GLOBAL PROPERTY LIBMDF_BOOTLIN_DEVELOPMENT_TARGETS)
  foreach(LIBMDF_BOOTLIN_TARGET IN LISTS LIBMDF_BOOTLIN_DEVELOPMENT_TARGETS)
    add_test(NAME ${LIBMDF_BOOTLIN_TARGET}_uses_bootlin_runtime
      COMMAND ${CMAKE_COMMAND}
              -DREADELF=${CMAKE_READELF}
              -DEXECUTABLE=$<TARGET_FILE:${LIBMDF_BOOTLIN_TARGET}>
              -DINTERPRETER=${LIBMDF_BOOTLIN_LOADER}
              -DRUNTIME_DIR=${LIBMDF_BOOTLIN_sysroot}/lib
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/assert_bootlin_runtime.cmake)
    set_tests_properties(${LIBMDF_BOOTLIN_TARGET}_uses_bootlin_runtime PROPERTIES
      LABELS "unit;lifecycle;runtime"
      TIMEOUT 10)
  endforeach()

  if(LIBMDF_BUILD_HOST_TESTS AND CMAKE_SYSTEM_NAME STREQUAL CMAKE_HOST_SYSTEM_NAME
     AND CMAKE_SYSTEM_PROCESSOR STREQUAL CMAKE_HOST_SYSTEM_PROCESSOR)
  add_test(NAME lifecycle_dependencies COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lifecycle_dependencies.sh")
  set_tests_properties(lifecycle_dependencies PROPERTIES LABELS "host;lifecycle;packaging;lua" TIMEOUT 120)

  add_test(NAME release_privacy_negative COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_release_privacy_negative.sh)
  set_tests_properties(release_privacy_negative PROPERTIES
    LABELS "host;unit;packaging"
    TIMEOUT 10
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

  add_test(NAME cmake_option_matrix COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cmake_options.sh)
  add_test(NAME cmdf_install_boundary COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cmdf_install.sh)
  set_tests_properties(cmdf_install_boundary PROPERTIES LABELS "host;unit;packaging" TIMEOUT 90)
  set_tests_properties(cmake_option_matrix PROPERTIES
    LABELS "host;unit;packaging"
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  endif()
endif()

if(LIBMDF_BUILD_TESTS)
  set(test_scratch "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  file(MAKE_DIRECTORY "${test_scratch}")
  get_property(registered_tests DIRECTORY PROPERTY TESTS)
  foreach(test IN LISTS registered_tests)
    set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT "TMPDIR=${test_scratch}")
  endforeach()
  foreach(test test_public_api test_contracts test_zero_ansi memory_public_api memory_contracts test_cmdf test_pager)
    if(TEST ${test})
      set_property(TEST ${test} PROPERTY WORKING_DIRECTORY "${test_scratch}")
    endif()
  endforeach()
  foreach(target test_public_api test_cmdf test_pager)
    if(TARGET ${target})
      target_compile_definitions(${target} PRIVATE "LIBMDF_TEST_SCRATCH_DIR=\"${test_scratch}\"")
    endif()
  endforeach()
endif()
