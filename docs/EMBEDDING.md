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

## Rewriting the plan of a body

An extension of its own, loaded beside this one, can change the steps of a `DO`, a procedure or a function before they
run: put queries together, fold a loop, or put in a step that it runs itself. `test/rewriter/rewriter_extension.cpp`
does all three, and CI runs the tests of the language with it.

It builds with the sources of this extension, as above, but does not call `RegisterPlducksql`. All that it uses is in
`pl_operators.hpp`; `pl_marks.hpp` has the names of variables in statements. Both build against the same DuckDB commit.
The name of the nodes has the version of the header in it: with another one `FindPlRoot` finds nothing and the plan stays.

1. Register a `duckdb::OptimizerExtension` with a `pre_optimize_function`. `FindPlRoot(*plan)` gives the body, or nothing.
   It comes when a `DO` is planned, and when a procedure, a function or the text of an `EXECUTE` is compiled: often once
   for many calls. `signature` has the name and the parameters, which are variables of the body.
2. Each node below is a `LogicalPlNode` with a `PlPlanNode`: its type, targets, expressions and statement. Nodes may be
   changed, moved, removed and replaced.
3. `GetPlEffects(context, root, node)` says which variables and tables a node reads and sets, and whether it may leave the
   order of the steps. **Leave a node in its place when `is_known` is false.**
4. A step of your own is a `LogicalPlStep`, whose children are assignments and queries, and a `PhysicalPlStep` with
   `Run(PlFrame &)`. The frame reads and sets variables, runs a child, or several with `RunTogether`.

- **Keep the meaning**: the same rows, errors, `FOUND` and `ROW_COUNT`. Nothing checks that.
- `RunTogether` gives what the children give one after the other, whatever they are. Those that are sure to only read run
  at the same time, as many as `plducksql_parallel_steps` allows; the others wait for their turn. After an error in one
  of several that run, those that are not done run again one by one, to give the error of the first.
- Let an error of a child through: a handler of the block may be there for it.
- A platform has checked the block before. What a rewriter adds is checked by nobody.
- A function runs for many calls at once. A step whose `CanBatch` is true gets them as rows, with `RowCount`, `GetAll` and
  `SetAll`; with any other step the function runs call by call, and so it does when it has an `EXCEPTION`. Children run
  together only for a single row.
- A step of a function may run on several threads at the same time, and is kept longer than the context it was made in.
- `CREATE FUNCTION` and `CREATE PROCEDURE` check a body without the rewriters.

A function of one `RETURN QUERY` has no nodes where its query is put into the plan of the caller: a rewriter sees it there
as DuckDB's own operators. The plan then has tables that only the function may read. A platform whose checks or rules go
by the tables of a plan, or whose functions hide rows from their callers, sets `plducksql_inline = false`.

`plducksql_inline`, `plducksql_threads` and `plducksql_parallel_steps` are settings like any other: a platform that
relies on them has to refuse their `SET` to its users.
