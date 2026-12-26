# The language inside another extension

An extension that decides what its users may do builds the language into itself and checks each `DO` before it runs.
`test/host/test_host.cpp` is a small one, built and run by CI.

```cmake
include(${CMAKE_CURRENT_SOURCE_DIR}/plducksql/plducksql_sources.cmake)
include_directories(${PLDUCKSQL_INCLUDE_DIR})
build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES} ${PLDUCKSQL_SOURCES})
```

- `RegisterPlducksql(loader, version)` of `pl_register.hpp`, called from its `Load`, adds the language. A binary has the
  sources once. A database that has the language already refuses it: do not load the extension `plducksql` beside it.
- Both build against the same DuckDB commit.

## Checking

Implement `PlPlatform` (`pl_platform.hpp`), one object for each statement of a user:

| | |
| --- | --- |
| a parsed `DO` | `CheckPlStatement(statement, platform)`; false: it is another statement, and nothing was checked |
| a body the platform keeps itself | `ParsePlFunctionBody`, `CheckPlBlock`, then `CompilePlBlock` and `PlExecutor` for a call |
| the text of an `EXECUTE` | the same object is called when it is reached, nothing to do |

- **A `DO` that nobody checks runs with all rights.** The platform has to see every statement of a user, and to refuse
  the other statements of the language, `CREATE FUNCTION`, `CREATE PROCEDURE` and `DROP PROCEDURE`, if a user may not
  run them.
- The names of variables are marked in what the platform gets. `GetVariableNames` tells one from a column and
  `GetTableVariable` a table variable from a table (`pl_marks.hpp`): a table variable needs no right.
- The body of a stored procedure or function is not shown. The right to call it is decided at `CALL`, and in queries
  where the platform decides on functions.
- The platform keeps what it needs to know of the user: the object may be called long after the statement was parsed.
