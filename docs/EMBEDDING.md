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
| a tree made from another language, as T-SQL | `MakePlStatement` makes it a `DO`, then as above |
| a body the platform keeps itself | `ParsePlFunctionBody`, `CheckPlBlock`, then `CompilePlBlock` and `PlExecutor` for a call |
| the text of an `EXECUTE` | the same object is called when it is reached, nothing to do |

- **A `DO` that nobody checks runs with all rights.** The platform has to see every statement of a user, and to refuse
  the other statements of the language, `CREATE FUNCTION`, `CREATE PROCEDURE` and `DROP PROCEDURE`, if a user may not
  run them.
- `EXPLAIN ANALYZE DO` runs the block. `CheckPlStatement` and `GetPlBlock` look below an `EXPLAIN`, so give them the
  whole statement.
- The names of variables are marked in what the platform gets. `GetVariableNames` tells one from a column and
  `GetTableVariable` a table variable from a table (`pl_marks.hpp`): a table variable needs no right.
- The body of a stored procedure or function is not shown. The right to call it is decided at `CALL`, and in queries
  where the platform decides on functions.
- The platform keeps what it needs to know of the user: the object may be called long after the statement was parsed.
- A table that the block creates is not in the catalog yet when the block is checked. The parts come in the order of the
  text, so the platform can keep the names of a `CREATE TEMP TABLE` it has seen. It then has to write such a name out,
  as `temp.main.t`: the `CREATE` may stand in a branch that is not taken, and a bare `t` would find another table.

## A tree of your own

The nodes of `pl_tree.hpp` are made and changed like DuckDB's own: `PlBlock`, `PlIf`, `PlLoop` and the others, with
statements, expressions and types of DuckDB as leaves. A variable is a column name in them, as in a parsed body.
`MakePlStatement(block, text)` gives an `SQLStatement` that runs as a parsed `DO` does; the text, which may be empty,
is shown in errors and never read. It refuses what a parsed body refuses: statements that are not allowed, `EXIT`
outside a loop. A call is a `PlCall`, not a `CallStatement`.
