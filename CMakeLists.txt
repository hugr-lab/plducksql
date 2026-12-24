cmake_minimum_required(VERSION 3.5...3.29)

project(PlducksqlExtension)

set_extension_version_sources(plducksql src/plducksql_extension.cpp)

include_directories(src/include)

build_extension_library(plducksql src/plducksql_extension.cpp)

install(
  TARGETS plducksql_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
