cmake_minimum_required(VERSION 3.5...3.29)

project(PlducksqlExtension)

set_extension_version_sources(plducksql src/plducksql_extension.cpp)

include_directories(src/include)

build_extension_library(
  plducksql
  src/pl_batch.cpp
  src/pl_connection.cpp
  src/pl_error.cpp
  src/pl_executor.cpp
  src/pl_function.cpp
  src/pl_grammar.cpp
  src/pl_marks.cpp
  src/pl_plan.cpp
  src/pl_plan_function.cpp
  src/pl_procedure.cpp
  src/pl_program.cpp
  src/pl_query_walk.cpp
  src/pl_storage.cpp
  src/pl_table_function.cpp
  src/pl_table_variable.cpp
  src/pl_tree.cpp
  src/pl_variables.cpp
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
    plducksql_cpp_test test/cpp/main.cpp test/cpp/test_executor.cpp
                       test/cpp/test_tree.cpp)
  target_include_directories(
    plducksql_cpp_test
    PRIVATE ${CMAKE_SOURCE_DIR}/extension/core_functions/include)
  target_link_libraries(plducksql_cpp_test plducksql_extension
                        core_functions_extension duckdb_static)
endif()
