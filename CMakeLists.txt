cmake_minimum_required(VERSION 3.5...3.29)

project(PlducksqlExtension)

set_extension_version_sources(plducksql src/plducksql_extension.cpp)

include_directories(src/include)

build_extension_library(
  plducksql
  src/pl_grammar.cpp
  src/pl_plan.cpp
  src/pl_plan_function.cpp
  src/pl_tree.cpp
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
  add_executable(plducksql_cpp_test test/cpp/test_tree.cpp)
  target_link_libraries(plducksql_cpp_test plducksql_extension duckdb_static)
endif()
