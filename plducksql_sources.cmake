# What an extension compiles to have the language inside it: this one, and any
# other that builds it in (docs/EMBEDDING.md). A binary has the sources once

set(PLDUCKSQL_INCLUDE_DIR ${CMAKE_CURRENT_LIST_DIR}/src/include)
set(PLDUCKSQL_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_batch.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_connection.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_effects.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_error.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_executor.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_fold.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_function.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_grammar.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_inline.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_marks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_operators.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_plan.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_plan_function.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_platform.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_procedure.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_program.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_query_walk.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_register.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_storage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_table_function.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_table_variable.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_threads.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_tree.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/pl_variables.cpp)
