# Spec 006: the steps of a body as nodes of DuckDB's plan

- **Status**: implemented
- **Date**: 2027-01-02
- **Author**: Vladimir Gribanov

## Summary

The steps of a body, `IF`, loops, assignments and queries, become logical and physical operators of DuckDB's plan.
Another extension can then rewrite them through DuckDB's own `OptimizerExtension`, without a change here: turn a loop
into one query, or run steps at the same time.

## Problem

- For DuckDB a `DO` is one table function. What is inside is known to this extension alone, so each optimization of the
  steps has to be written here.
- A loop that inserts a row per turn costs a query per turn: 121 ms for 1000 rows, where the same as one
  `INSERT .. SELECT` takes 0.4 ms. Two independent reads that keep one thread busy each take 63 ms one after the other
  and 32 ms together (Apple silicon, measured with a prototype).
- A function whose body is one query or one expression is still a closed step for the query that calls it: no filter gets
  into it, and DuckDB cannot plan the two as one.
- The variables of a body are not counted towards `memory_limit`, and nothing says how many cores a body may take.
- The queries of a body do go through all of DuckDB today, also through the optimizers of others and the rewriter that
  sends a query to an attached remote database. That has to stay so, and no test holds it.

## Design

This changes [spec 001](../001-procedural-language/spec.md): there the nodes of a body are a plan of this extension
alone, and the caller's plan sees one operator. Its reasons for planning a query only when it is reached, and for an
executor of its own, hold here too.

### The nodes

- After DuckDB has bound a `DO`, its plan is replaced, by `PlannerExtension::post_bind_function`, with a tree of
  `LogicalExtensionOperator`: one node for each statement of the body, nested as the body is.
- The `OptimizerExtension`s of everyone get that tree, before and after DuckDB's own optimizers. They may change, move,
  remove and replace nodes, or put in some of their own.
- Each node then gives its physical operator. DuckDB sees one source, the root, which runs those below it.
- **A query is a leaf that is not bound.** It holds the statement with its variables marked, and is bound when control
  reaches it: the block may create its table, a `RECORD` has no type before its assignment, and the remote rewriter
  works on a statement that is not bound yet.
- **What a node says of itself** (`GetPlEffects`): the variables that it reads and sets, with their types; the tables that
  it reads and writes; whether it may leave the order of the steps (`EXIT`, `RETURN`, `RAISE`). Where that is not known, as
  for `EXECUTE`, `CALL`, DDL, a named transaction or a function that may write, it says so, and a rewriter has to leave
  the node in its place. It goes by the names in the statement and by what the catalog has under them: views and macros
  are looked into, and so are the defaults, foreign keys and triggers of a table that is written. A volatile function,
  `random()` too, and a function in `FROM` that is not known to only read make the node unknown.
- `EXPLAIN DO $$ .. $$` shows the nodes after all optimizers, with the text of each query. `EXPLAIN ANALYZE` runs the
  block; DuckDB names every operator of an extension `EXTENSION` there, and times the block as a whole.
- Types, and functions in expressions, are bound when the physical plan is made, after the optimizers. Which databases
  the expressions write to, as `nextval` does, is therefore told to DuckDB when the block starts, not when it is bound.

### How it runs

- The executor of today stays. The root turns the physical nodes into its flat program, so a block that nobody has
  changed runs as it does now.
- **A physical operator of somebody else is one step of that program.** It gets a frame through which it reads and sets
  variables, runs a leaf, and runs several leaves together. Those that only read are planned one after the other and run
  at the same time, in the transaction of the block, where they see its uncommitted rows. The leaves are assignments and
  queries.
- **Leaves that run together give what they give one after the other.** The frame sees to it, not the rewriter: a leaf
  that may write, or reads what one before it sets, waits for its turn, and so does everything once the transaction
  reaches a database that is not DuckDB's, which may allow one query at a time. An error of one query stops the others in
  its transaction, and which is the first depends on the moment. So after an error the leaves that are not done run
  again one by one, which is safe as they only read, and the first in the order of the text raises its error.
- Steps that write keep their order: each sees what the one before it has written.

### The contract

- One header, `pl_operators.hpp`, with the kinds of nodes, what they say of themselves and the frame. Like DuckDB's own
  interface it holds for one commit of DuckDB and one version of the header. That version is a part of the name of the
  nodes, which DuckDB's own interface gives: a rewriter that was built for another one finds none and leaves the plan
  alone, without reading a field that may have moved.
- A rewriter in a binary of its own is built with the sources of this extension and does not register them. What runs
  the block stays this extension's: the frame is an interface.
- **A rewriter keeps the meaning**: the same rows, errors, `FOUND` and `ROW_COUNT`. Nothing checks that, as with any
  optimizer of DuckDB.
- `SET plducksql_optimizer = false` hides the nodes from all rewriters, to find out which one is wrong.

### Procedures and functions

Their bodies, and the text of an `EXECUTE`, become the same nodes and go through the same rewriters when they are
compiled. What is kept for later calls is the result, with the physical operators of others in it. `CREATE` only checks
a body, without rewriters. When no other extension has registered an optimizer, the nodes are not made at all.

A function runs for a batch of rows at once: a step of somebody else says whether it can, and otherwise its function runs
a row at a time. So does one with a handler, as the rows of a batch go on one by one after an error. Steps run together
only where there is a single row.

### As much as possible in DuckDB's own operators

DuckDB's operators and functions are vectorised, parallel and keep to its limits. So the nodes of this extension only
steer, and the work is DuckDB's:

- An expression runs in DuckDB's `ExpressionExecutor`, for up to 2048 rows at once, and a query of a function runs once
  for all of them where its meaning allows. Both are so today and stay so.
- **A body that is one expression or one query is put into the caller's plan**, as a macro is. Then filters, the choice
  of columns and parallel scans reach into it:
  - `RETURN expression`, when the function is created, with the rules of
    [spec 003](../003-functions-and-procedures/spec.md). Assignments before it go into its place when each value is read
    exactly once, and not in a part that may be skipped, as that of a `CASE`: its error would be lost.
  - `RETURN QUERY query` of a table function, when a call whose arguments are known is bound: `FROM f(1)`, `f($1)` and
    a call in another such body. Assignments before it are computed at that moment. They hold no query and nothing that
    another moment would change, as `now()` does.
- **The names stay those of the author**: the search path, and the caller's temporary tables are not seen. Conflicts of
  names are found as before.
- **What would change an answer or an error is not put there**, and the call runs as before: a `VOLATILE` function; a
  handler; a cast to a column of the result that may fail, as nobody may read that column; a function that asks for the
  search path, as `current_schema()`; a function in `FROM` that is not known to only read files or count; a function
  inside itself; a limit in `plducksql_threads`; an error while the query is bound, which comes again with its place.
- A query that reads a remote database stays a call as well: it is sent whole, where a part of a plan would be a scan.
- `FROM t, f(t.x)` stays a call too. It runs for 2048 rows at once, with one query for all of them where that is possible.
- An error while the query runs no longer names the line of the body, as with a macro. Of two assignments that fail, the
  error may be that of the second.
- What cannot be put there stays a node, and each query in it is still a plan of DuckDB with all its operators.

### Memory

- All that a body keeps is counted towards `memory_limit`: table variables, rows read ahead, rows of the result, and the
  variables. A value that does not fit is not assigned, and a handler can take the error, `53200`. The queries of a
  body have the `operator_memory_limit` of the caller.
- What has rows spills to disk: table variables, rows read ahead and rows of the result, as today. A single value does
  not: DuckDB needs it whole. One that does not fit is an out of memory error, and rows belong in a table variable.
- `t TABLE (..) IN MEMORY` keeps a table variable from being spilled. It reserves its memory with DuckDB's
  `TemporaryMemoryManager`, as a join, a sort and an aggregate do: within the `operator_memory_limit` of the connection,
  and the others see it and go to disk earlier. When it is not given enough, that is the error `53200`. An
  assignment or an `INSERT` of a query has then changed nothing; of `INSERT .. VALUES` the row may be there.

### Cores

- All queries of a body share the threads of DuckDB, `threads` in number. Steps at the same time never add threads.
- Both settings belong to a connection (`SET SESSION`), or to all of them (`SET GLOBAL`):
  - `plducksql_parallel_steps` is how many steps of one call may run at the same time. The default is 1: a rewriter may
    then mark steps, and they run one by one.
  - `plducksql_threads` is how many threads one query of a body may take, 0 for no limit, the default. DuckDB has only
    `threads`, for the whole database. But its pipelines ask each operator how many threads it allows, so an operator
    of ours above each scan, aggregate, sort, window function and `DISTINCT` sets the limit. It does not reach the work
    between pipelines: building the hash table of a large join takes more.
- Together they bound a call: two steps with two threads each take four.

### The first rewriter

It comes with this extension and uses nothing but the contract: a `FOR` over a query whose body is one
`INSERT .. VALUES` becomes `INSERT .. SELECT`. It gives the same rows in the same order, `FOUND` and `ROW_COUNT`. The loop
stays where that, or an error, could be another one:

- The query reads the table that is written, or the table has a trigger or a foreign key.
- A volatile function; in a value also a query, an aggregate, or something that is not sure to be a scalar function.
- The text of the query does not say how many columns it has, as with `SELECT *` from a table, or the row leaves one of
  them out: DuckDB would not compute it, and its error would be lost.
- `ON CONFLICT`, `RETURNING`, `WITH`, several rows, or `preserve_insertion_order = false`.
- The variable is a `RECORD` from outside of the loop: it keeps the last row.
- A handler around the loop could catch the error of the query, and cannot catch that of a write. A procedure and the text
  of an `EXECUTE` do not know what is around their call. So they fold only what goes into a table variable of their own.
- The body runs a `CALL` or an `EXECUTE`, or creates something other than a table: names may then mean something else
  when the loop is reached.

Two errors change their place: one of the query names the line of the `INSERT`, and one of binding the `INSERT` comes also
when the query has no row.

### Steps

1. **Done.** Nodes for `DO`, logical and physical, over the executor of today; `EXPLAIN`; variables counted towards
   `memory_limit`; a test for a remote database.
2. **Done.** The contract: what a node says of itself, the frame and steps of somebody else, for a `DO`; the limits of
   cores; a test extension with a rewriter and an operator. An operator that is not a step of a body is still an error.
3. **Done.** Procedures, functions and the text of an `EXECUTE`.
4. **Done.** Bodies put into the caller's plan.
5. **Done.** The rewriter of `FOR`; `IN MEMORY`.

## Enforcement & security

- A platform ([spec 005](../005-walk-and-dynamic-sql/spec.md)) checks the tree before there is a plan, and nothing of
  that changes. A rewriter is code in the process, installed by an administrator, and is trusted as any optimizer is. It
  only gets statements that the platform has already rewritten.
- The finished text of an `EXECUTE` is checked when it is reached, before its nodes are made.
- A function in the caller's plan shows what is in it: its tables in `EXPLAIN`, and with a condition of the caller below
  its own, how many hidden rows that meets in `EXPLAIN ANALYZE`. Where functions hide rows from their callers, a platform
  sets `plducksql_inline = false` and keeps users from changing it. DuckDB itself leaves a condition that may fail above
  a join, so no hidden value was found in an error.

## Testing

- All tests of the language, with the nodes and with `plducksql_optimizer = false`: the same answers.
- The same with an extension loaded from a file that puts all neighbouring steps into steps of its own, which run them at
  the same time where the frame allows it.
- That extension, which also folds a loop and runs two reads at the same time: in a transaction
  with uncommitted rows, a temporary table and an attached database, and with errors in both.
- A toy remote database that records what it is sent: a query of a body, with variables and in a loop, arrives whole.
- Memory: variables, table variables and results larger than `memory_limit`, with and without `IN MEMORY`; the limit is
  kept, files are written where it is said above, and nothing is left after an error.
- Cores: the number of threads that are busy under each setting.
- A function put into the caller's plan and the same one kept as a node: the same answers and errors, and the speed of
  a macro.
- Speed: a `DO` of one statement and one of 50 `IF`, against the version before.
- AddressSanitizer and ThreadSanitizer.

## What was measured

A prototype with nodes for blocks, assignments, queries and `FOR`:

- DuckDB's optimizers and its check of plans leave the nodes alone.
- Two reads at the same time gain nothing, 41 to 43 ms against 44, when each of them uses all cores by itself.
- The nodes cost nothing that can be seen in a block of one statement, 90 µs, and about 0.4 ms in one of 50 `IF`, which
  takes 1.4 ms. Step 1 found 0.3 ms, about 1 µs for each of its 250 nodes, and a profile puts it into DuckDB: each of its
  optimizers, and the search for correlated subqueries before them, walks the whole tree. `plducksql_optimizer = false`
  saves it.
- ThreadSanitizer and AddressSanitizer find nothing in reads at the same time, with functions, macros and a file.

- A limit of 2 threads on one connection, over 30,000,000 rows: a sum, a `GROUP BY` of 1,000,000 groups and a join keep
  1.9 to 2.0 cores busy, where a connection without it keeps 6.3 to 7.8 of 8.

Step 2, Apple silicon:

- Two `count(DISTINCT ..)` over 5,000,000 rows, five times: 573 ms one after the other and 282 ms together with one thread
  each, 370 and 189 with two, 179 and 167 without a limit.
- A limit of 2 keeps 1.9 to 2.1 cores busy for a sum, a `GROUP BY`, a window function, a sort and a `DISTINCT` over
  3,000,000 rows, where 6 to 7 are without it. A join of the table with itself keeps 2.6 to 3.0, and 1.7 with a limit of 1.
- A block that nobody has changed takes as long as after step 1: 81 µs for one statement.
- With PostgreSQL attached, reads of it and of DuckDB give the same answers as one by one, rows that are not committed too.

Step 3: without a rewriter the calls of functions and procedures and an `EXECUTE` take as long as before.

Step 4, Apple silicon, a function over 20,000,000 rows against the version before and a macro:

| | before | now | macro |
| --- | --- | --- | --- |
| `FROM f(5) WHERE i = ..` | 135 ms | 6 ms | 1 ms |
| `FROM f(5) GROUP BY g` | 253 ms | 12 ms | 9 ms |
| a function of two assignments and a `RETURN`, for each row | 112 ms | 6 ms | 5 ms |
| a call that gives one row, from a loop | 305 µs | 225 µs | 110 µs |

A call that cannot be put there takes 30 to 60 µs more than before: its body is read once more when it is bound.

Step 5, the same machine, against the same loop turn by turn (`plducksql_optimizer = false`):

| | turn by turn | one `INSERT` |
| --- | --- | --- |
| 20,000 rows into a table | 2.5 s | 2 ms |
| 1,000,000 rows into a table variable of a function | 750 ms | 11 ms |

`IN MEMORY` is no faster while there is memory enough: a query over 1,000 rows, 5,000 times, takes 0.69 s with and without
it. It is for a table that must not go to disk.

Not tried: a table with a trigger; a rewriter in a file of its own on Windows.

## Alternatives considered

- **Rules over the plan of this extension**, with a registry of its own: another mechanism beside the one DuckDB has,
  which every extension would have to learn.
- **All queries bound before the block runs**: not possible for a table that the block creates.
- **Each query as a pipeline of one DuckDB plan**: an error stops a whole plan, so nothing could be caught, and a plan
  runs once, without turns.

## Follow-ups

- Several row sets and messages: spec 007.
- **Aggregate functions and casts written in the language**, each with a spec of its own. An aggregate has to be
  vectorised to be of use, and the nodes are made with that in mind: its state is a row of variables for each group, so
  one step works on the states of many groups at once, and a body made of DuckDB's own aggregates is put into the plan
  as those. Its states count towards the limits and spill as the rest does.
- Rewriters for independent reads and for more kinds of loops; `FOR` turns at the same time.
