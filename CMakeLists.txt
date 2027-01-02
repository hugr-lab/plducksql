cmake_minimum_required(VERSION 3.5...3.29)

project(PlducksqlExtension)

set_extension_version_sources(plducksql src/plducksql_extension.cpp)

include(${CMAKE_CURRENT_SOURCE_DIR}/plducksql_sources.cmake)
include_directories(${PLDUCKSQL_INCLUDE_DIR})

build_extension_library(plducksql ${PLDUCKSQL_SOURCES}
                        src/plducksql_extension.cpp)

install(
  TARGETS plducksql_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

# --- C++ tests of what SQL cannot reach ---
if(BUILD_UNITTESTS
   AND NOT EXTENSION_TESTS_ONLY
   AND NOT EMSCRIPTEN)
  add_executable(
    plducksql_cpp_test
    test/cpp/main.cpp test/cpp/test_executor.cpp test/cpp/test_nodes.cpp
    test/cpp/test_rewriter.cpp test/cpp/test_tree.cpp
    test/rewriter/rewriter_extension.cpp)
  target_include_directories(
    plducksql_cpp_test
    PRIVATE ${CMAKE_SOURCE_DIR}/extension/core_functions/include)
  target_link_libraries(plducksql_cpp_test plducksql_extension
                        core_functions_extension duckdb_static)

  # an extension of somebody else that rewrites the plan of a DO, as a file:
  # scripts/ci/test_with_rewriter.sh
  if(NOT WIN32)
    build_loadable_extension(
      plducksql_test_rewriter " " test/rewriter/rewriter_extension.cpp
      ${PLDUCKSQL_SOURCES})
  endif()

  # another extension that builds the language into itself: from the list alone
  add_executable(plducksql_host_test test/host/test_host.cpp
                                     ${PLDUCKSQL_SOURCES})
  target_include_directories(
    plducksql_host_test
    PRIVATE ${CMAKE_SOURCE_DIR}/extension/core_functions/include)
  target_link_libraries(plducksql_host_test core_functions_extension
                        duckdb_static)
endif()
