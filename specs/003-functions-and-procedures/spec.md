# Spec 003: functions and procedures

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: Vladimir Gribanov

## Summary

`CREATE FUNCTION` and `CREATE PROCEDURE` store a body of the language ([spec 001](../001-procedural-language/spec.md))
under a name. A function is called in a query and works on a batch of rows at once, its queries included. A procedure is
called with `CALL`, may write, and returns rows, `OUT` parameters or nothing.

## Problem

An anonymous block ([spec 002](../002-anonymous-block/spec.md)) has no name, no parameters and no result. A macro has
all
three, but holds one query: logic with branches and loops becomes a recursive CTE that few can read. And a client that
calls such logic for each row pays for a query each time.

```sql
CREATE FUNCTION path_cost(node BIGINT) RETURNS BIGINT AS $$
DECLARE
  cost BIGINT := 0;
  p    BIGINT := node;
BEGIN
  LOOP
    p := SELECT parent FROM tree WHERE id = p;
    EXIT WHEN p IS NULL;
    cost := cost + p;
  END LOOP;
  RETURN cost;
END $$;

SELECT id, path_cost(id) FROM tree;
```

## Design

### What is in

| Part | Forms |
| --- | --- |
| scalar function | `CREATE [OR REPLACE] FUNCTION f(a type [DEFAULT value], ..) RETURNS type [IMMUTABLE \| STABLE \| VOLATILE] [WITH (NO_PARALLEL)] AS $$ .. $$` |
| table function | the same with `RETURNS TABLE (a type, ..)` |
| procedure | `CREATE [OR REPLACE] PROCEDURE p([IN \| OUT \| INOUT] a type [DEFAULT value], ..) [RETURNS TABLE (..)] [WITH (NO_PARALLEL)] AS $$ .. $$` |
| parameter of any type, any number of values | `a ANY`, `a ANY[]`; `VARIADIC xs type[]` as the last one |
| call | `f(x)` in an expression, `FROM f(x)` and `FROM t, f(t.x)`, `CALL p(..)`; arguments by place or by name |
| call in a body | `CALL p(a, x);` with a variable in the place of an `OUT` or `INOUT` parameter; `rc := CALL p(a, x);` takes the return code, `RETURN QUERY CALL p(a, x);` the rows |
| result | `RETURN value;` in a function, `RETURN QUERY <query>;` and `RETURN NEXT value, ..;` for rows, `RETURN n;` in a procedure |
| table variable | `t TABLE (key BIGINT, v BIGINT);` in `DECLARE`, `SHARED t TABLE (..)`; `t := <query>;`, `INSERT INTO t ..`, `FROM t` |
| removal | `DROP FUNCTION [IF EXISTS] f`, `DROP PROCEDURE [IF EXISTS] p` |

The body is that of a block, with all its statements and rules. The rules of spec 001 for objects, `OUT`, defaults,
names and volatility hold here and are not repeated.

### Rules

- **A function only reads.** DML, DDL, `COPY` and `CALL` in its body are an error of `CREATE`. Its own table variables
  are the exception.
- **A function that reads the table its own statement writes**, as in `INSERT INTO t SELECT f(x) FROM ..`, may see rows
  that the statement has already written, as a `VOLATILE` function of PostgreSQL does. How many is not defined. DuckDB
  gives an extension no view of the table as it was before the statement. `FROM f(1)` is safe, see below.
- **A function that ends without `RETURN`** is an error of the call, as in PL/pgSQL. A table function simply ends.
- **Parameters** are variables of the body; `f.x` names one when a column has the same name. A new value may be assigned
  to an `IN` parameter; the caller does not see it.
- **`RETURNS` is required** in `CREATE FUNCTION`. Without it DuckDB takes the statement for a macro whose result is the
  text of the body.
- **`CREATE` checks** the syntax, names, types and refused statements. Tables are looked up when the step runs, so a
  function may be made before its table.
- **A procedure is not called in `FROM`**, and a function not with `CALL`. The error names the right form.

### A function runs on a batch

DuckDB hands a function up to 2048 calls at once. They go through the body together:

- An expression is computed for all rows that are at the step. `IF` and loops split and merge lists of rows. The
  executor of spec 002 does this already.
- **A query runs once for these rows, not once for each.** `x := <query>` becomes

  ```sql
  SELECT batch.row, q.* FROM batch LEFT JOIN LATERAL (SELECT true AS hit, * FROM (<query>)) q ON true
  ```

  where `batch` holds the variables the query uses. DuckDB removes the correlation. A row without a hit gets `NULL`, a
  second hit is the error of an assignment, and the number of hits gives `FOUND` and `ROW_COUNT`.
- **Row by row** is the other path, with the same answer. The plan of the query is looked at first, with the variables of
  one row; that finds conflicts of names too. This path is taken for
  - fewer than 8 rows, where it is faster. `SET plducksql_batch_rows` changes the number, 0 switches batches off;
  - a volatile function or a sample: each call has its own `random()`;
  - a remote database, which gets the whole query with the values of a call;
  - a query that failed on the batch. DuckDB cannot decorrelate `LIMIT x` with a variable, and a batch may compute a value
    that no single call looks at. Nothing was written, so the rows run again one by one and give the answer or the error.
- The query of a `FOR` still runs for each row: a batch would not keep the order of its rows.
- Where the query leaves the order open, as `list(x)` without `ORDER BY`, the two paths may differ.
- The order in which calls reach a step is not defined. Nothing depends on it, as a function does not write.
- An error in one call ends the query, as in any function of DuckDB.

Measured with a probe on v2.0.1, one thread, Apple M4 Max; the sums agreed. "By hand" is one SQL statement for all
calls:

| Body | Calls | Row by row | Batch | By hand |
| --- | --- | --- | --- | --- |
| two queries, `IF`, `WHILE` | 2048 | 306 ms | 7.5 ms | 7.1 ms |
| the walk up a tree above | 2048 | 1140 ms | 3.4 ms | 1.9 ms |
| two queries, `IF`, `WHILE` | 98,304 | - | 310 ms | 92 ms |
| the walk up a tree | 98,304 | - | 174 ms | 15 ms |

20 of 22 bodies gave the same answer or the same error on both paths. The two others are `LIMIT x` and `OFFSET x`;
`random()` differed in a check of its own.

Step 2 as built, one thread, the same machine, 2048 calls: one lookup 262 ms row by row and 8 ms on a batch, the walk up
the tree 1089 ms and 6 ms.

What remains against SQL by hand is the query repeated for every 2048 calls. Larger batches are not in this spec.

### A function with rows

- `RETURN NEXT` gives one row, a value for each column. `RETURN QUERY` gives the rows of a query and sets `FOUND` and
  `ROW_COUNT`. The body goes on after both; `RETURN` without a value ends it. Values are cast to the columns, whose
  names are not variables.
- **`FROM f(1)`** is one call. Its rows leave while it runs and keep the order of the body, so `LIMIT` ends the
  function early. DuckDB reads ahead on other threads: an error in a row that nobody asked for may still show up.
- When the transaction has written, or the statement around writes, the function runs to its end first:
  `INSERT INTO t FROM f(1)` does not feed `f` its own rows.
- **`FROM t, f(t.x)`** runs on a batch, with the rules above. DuckDB hands a table function such calls one by one, so
  the extension plans them as a scalar function that gives a list of rows for each call, and an `UNNEST` over it. The
  rows of a batch are in memory. They come in no order. DuckDB makes one call for equal arguments, unless the function
  is volatile.
- A query in the place of an argument, `f((SELECT 1))`, takes this second way.
- `f(1).a` needs an alias, `FROM f(1) AS q`: DuckDB gives a macro none.

Measured on the same machine, a function that returns 10 rows for its argument with one `RETURN QUERY`, 2000 calls, 8
threads: 127 ms row by row, 7 ms on a batch. One call: 100 million rows of one `RETURN QUERY` 0.35 s, a million
`RETURN NEXT` in a loop 0.46 s.

### Table variables

A table that lives in the call and not in the database: a work list, the rows found so far, the answers already known.

- `t := <query>` replaces the rows, `INSERT INTO t <query or VALUES>` adds some, and any query of the body reads `t` as
  a table. `UPDATE`, `DELETE` and indexes are not in this spec. A block and a procedure may use them too.
- **Writing to one is allowed in a function**: nobody outside sees it.
- **Where it lives.** A local one belongs to its call and is freed with it, also after an error, and recursion gives
  each call its own. One marked `SHARED` belongs to the outermost call, and all calls of the same function or procedure
  below it see it; two outermost calls never share.
- **How it is kept**: DuckDB's `ColumnDataCollection`, one for the variable in all calls of the batch, with the number
  of the call as a hidden column. It counts towards `memory_limit` and spills to disk. One that is
  declared `IN MEMORY` does not ([spec 006](../006-plan-nodes/spec.md)).
- **It is read on a batch.** In the query of a step `t` becomes the rows of the collection with the number of the call
  at hand, so one query serves all calls. `INSERT INTO t` adds the rows of all calls at once in the same way.
- **Names**: a table variable and a table of the database that answer to the same bare name are an error in a query, as
  a variable and a column are. `schema.t` is the table. A `WITH t AS (..)` hides the variable, as it hides a table, but
  cannot read it under the same name. DuckDB itself applies these rules: the variable enters the query as a `WITH`.
- `INSERT INTO t` takes a list of columns, those not named are `NULL`; one row of `VALUES` needs no query. `RETURNING`,
  `ON CONFLICT` and `BY NAME` are errors. `t := <query>` and `INSERT` set `FOUND` and `ROW_COUNT`.
- A `FOR` over a table variable goes through the rows that were there when it started. A block that is entered again
  starts with an empty table.
- The rows never leave for an attached database: a query that reads a table variable runs in DuckDB, and only its parts
  without one are sent.
- **`SHARED` needs a procedure for now**, it is an error in a function and in a block. The calls of a procedure are on
  a stack of our own, one at a time. A function calls itself through DuckDB, on several threads and with a vector of
  calls that may belong to different outermost ones; to share a table there takes locks and gives up the batch. That
  waits for the decision on the recursion of functions.
- A small lookup by key is cheaper in a `MAP` or a `LIST` variable, which needs no query.

Measured in SQL written by hand on temporary tables, one thread, the same machine: 2048 calls that each read their own
20 rows took 3 ms as one query, and 156 µs a call one by one. In one call, 5000 lookups in 1000 rows took 435 ms with a
query each, 14 ms from a `MAP`, and 3 ms as one query for all of them.

Measured with the table variables, one thread, the same machine: 2048 calls that each fill a table with 20 rows and sum
them up take 8 ms on a batch and 400 ms one by one. In one block, `INSERT INTO t VALUES (..)` takes 0.9 µs a turn of a
loop, `INSERT INTO t SELECT ..` 55 µs, a lookup in a table of 1000 rows 0.1 ms.

### Properties

```sql
CREATE FUNCTION next_page(url VARCHAR) RETURNS VARCHAR STABLE WITH (NO_PARALLEL) AS $$ .. $$;
CREATE PROCEDURE load_day(d DATE) WITH (NO_PARALLEL) AS $$ .. $$;
```

- **`WITH (..)` before `AS`** is the place for what a function or procedure asks of those who run it. The list is
  DuckDB's own rule, that of `CREATE TABLE .. WITH (..)`, so another property needs no new grammar. An unknown name, a
  name that stands twice and a value where none belongs are errors of `CREATE`.
- **`NO_PARALLEL`** is the only one for now. It is for a body that reaches something which takes one caller at a time: a
  service with a limit, a file, an extension that is not safe on several threads. It says two things:
  - No step of the body runs at the same time as another one, whatever `plducksql_parallel_steps` says. So the rows of a
    `FOR` are read before its first turn, as with `MATERIALIZE`, and a function with rows runs to its end before the
    first one leaves: `LIMIT` does not end it early.
  - **Within one query the function is never called from two threads at once**, as with `PARALLEL UNSAFE` in PostgreSQL.
- **What it does not say.** One query of the body still takes several threads: `plducksql_threads` is for that. Calls from
  other queries and connections do not wait for each other. It holds for this body, not for what the body calls. Calls
  still come in batches, and in no defined order.
- **How the calls are kept apart.** All of a query with the call in an expression, or for each row of a table, runs on
  one thread for each pipeline, by the operator that `plducksql_threads` uses. That is not enough: DuckDB runs the sides
  of a `UNION ALL` at the same time (two scans under a limit of 1 took 0.74 s and 1.48 s of processor time). So the calls
  of one query also wait for one another: all those of functions with `NO_PARALLEL`, also when another function makes
  them. The calls that such a body makes do not wait for the one they belong to, that would never end: they take turns
  among themselves.
- **The price** is the speed of the whole query, not only of the call. Who needs the rest in parallel puts it into a table
  first.
- **Never put into the caller's plan**, neither as a macro nor as a query ([spec 006](../006-plan-nodes/spec.md)): there
  would be no call left to keep apart.
- A procedure is called once by its `CALL`, so there only the first of the two matters.
- It is kept in the header next to the body, survives `EXPORT`, and `plducksql_functions()` shows it. `CREATE OR REPLACE`
  without it takes it away.
- A `DO` has no properties: the settings of the connection are at hand there.

Tests: the most calls at the same time, counted by a function in C++, for a scan, a join, `UNION ALL`, `GROUP BY`, a
window and a table function, with and without the property; a function that calls itself through a query, and many at
once, end; the property after `EXPORT` and with the optimizer switched off; the errors of `CREATE`.

### A function of a single `RETURN`

It is stored as a plain macro and never reaches the executor, when the macro means the same:

- it is not `VOLATILE`, and the expression has no query, lambda or field;
- its functions and types are DuckDB's own. They are stored with their full names.

A macro is read with the names of its caller, so a query in it would look for its tables on the caller's path, and a
type or a function of the author might not be found. This is narrower than spec 001, which inlined any single `RETURN`.
A function that returns a query gets its speed from the batch. [Spec 006](../006-plan-nodes/spec.md) adds assignments
before the `RETURN`, and functions of one `RETURN QUERY`.

### A procedure

- One call is a batch of one. Its statements run as those of a block, in the caller's transaction.
- `CALL` gives the rows of the procedure, or one row of its `OUT` and `INOUT` parameters, or no rows.
- DuckDB makes `SELECT * FROM p()` of a `CALL p()`. The extension looks at the statement before it is planned, so the
  same words in a query, a macro or the body of a function are an error and nothing is written. `EXPLAIN CALL` does not
  run the procedure.
- A procedure with `RETURNS TABLE` runs to its end before its first row leaves, even if nobody reads them all.
- `CALL` refuses one that has rows and `OUT` parameters: it has one result to give. In a body
  `RETURN QUERY CALL p(..)` passes the rows of `p` on as rows of the caller, with the rules of `RETURN QUERY`; `OUT`
  parameters are set too. A plain `CALL` of a procedure with rows is an error, so that they are not lost unseen, and the
  number of columns is checked before `p` runs.
- An argument of a client's `CALL` cannot hold a query, and SQL's `PREPARE` does not take a `CALL`: both are rules of
  DuckDB. In a body an argument may hold a query, and a client's API may prepare a `CALL`.
- A name that is something else than a procedure is an error of `CREATE`; one that does not exist yet is looked up when
  the call is reached.
- `CALL` does not change `FOUND` and `ROW_COUNT` of the caller. The return code is an `INTEGER`; who runs the procedure
  through C++ can read it, and `rc := CALL p(..)` in a body. `RETURN NULL` gives 0. The code is assigned after the `OUT`
  parameters, as SQL Server does for `EXEC @rc = p @x OUTPUT`, so one variable may take both and keeps the code. Any
  error ends the procedure, while T-SQL goes on after some.
- A `FOR` of the caller does not see what the procedure writes: its rows are read first.
- In a body the values of `OUT` parameters reach the variables when the procedure returns. After an error the variables
  are unchanged. A variable cannot stand in two `OUT` places.
- A called procedure runs in the same executor, with a frame of its own on a stack in memory, not on the thread's stack.
  Its depth is limited to 10,000; more is an error.

Measured, one thread, the same machine: a call in a body 19 µs, with an `INSERT` in it 157 µs against 118 µs for the same
`INSERT` in the block; 10,000 nested calls 0.3 s, and 200 MB of memory when each also runs queries.

### Defaults

- A default is a constant of the type of its parameter, checked by `CREATE`. DuckDB computes it once, so `now()` would
  stand still: it is an error, and so is a query.
- DuckDB cannot read a macro again whose required parameter stands behind an optional one, and `EXPORT` writes one. Such a
  parameter gets a mark for a default, and the call refuses the mark.

### Storage

- The object is a DuckDB macro whose body calls a function of this extension with the text and its header: kind,
  parameters, result, volatility, the author's search path. It lives where macros do, in a database file or DuckLake,
  and
  follows transactions and `EXPORT`.
- Names in the body are looked up on the author's search path, past the caller's temporary objects.
- One name is one object across functions and procedures, checked at `CREATE`.
- `plducksql_functions()` lists the objects with kind, parameters, result and the source text: `duckdb_functions()`
  shows them as macros without types. An inlined function keeps its source in the tags of the macro. DuckLake and `EXPORT`
  do not keep tags: there it is a plain macro and not in the list.
- `CREATE OR REPLACE PROCEDURE` replaces only a procedure, and `DROP PROCEDURE` drops nothing else.
- The compiled code is kept with the call in the plan of a query, and all threads of the query share it. A cache for the
  connection is a follow-up.
- `DROP FUNCTION` is DuckDB's own. It refuses while a table depends on the function.
- A file attached under another name keeps working: the path of the author follows the new name.

### `ANY` and `VARIADIC`

They stand in for overloading, which is not there.

- **`x ANY`** has the type of its argument, `x ANY[]` is a list of any type. The body is compiled for the types of a
  call: two calls with other types in one statement each have their own code. An `INOUT` parameter gives that type back.
  An `OUT` parameter and `RETURNS` need a type.
- `CREATE` checks what does not depend on such a parameter, the call checks the rest, as with the variable of a `FOR`.
- **A bare `NULL`** has no type. The body may read such a parameter, but to assign to it is an error, as the value would
  be lost: write `NULL::INTEGER` in the call.
- **`VARIADIC xs INT[]`**, the last parameter, takes all further arguments as a list, as in PostgreSQL; none give an empty
  list. With `ANY[]` they get the common type that DuckDB finds for a list. It has no default and is not given by name.
- A call takes up to 100 values, a `CALL` in a body any number: a macro has a fixed list of parameters, so it has 100
  optional ones, and the call drops those that are not given. PostgreSQL's `f(VARIADIC list)` is not there: `VARIADIC`
  is a reserved word of DuckDB.
- A function with one of the two is not inlined: a macro would see the literal `'1'`, which DuckDB takes for a number
  too, and not a `VARCHAR`.

Measured, one thread, the same machine: 5 million calls with two arguments take 0.24 s with `INT`, 0.25 s with `ANY` and
0.26 s with `VARIADIC`. Planning a call takes 0.24 ms, and 0.6 ms with `VARIADIC`.

### Depth and errors

- A function that calls itself runs on the stack of the thread. 48 nested contexts are the limit: 48 calls in
  expressions, 24 through queries. More is an error.
- An error in a function does not abort the transaction by itself, as the function wrote nothing: `TRY(f(x))` works, and
  the statement that failed decides, as with DuckDB's own functions.
- `nextval` is a write. It is refused by `CREATE` in an expression, and by the call in a query.
- In the condition of a scan a function is called for the rows only. DuckDB would also try it on the statistics of a
  column, under their lock, and a body that reads the same column would wait for its own thread for ever.
- Volatility that is not given follows from the body: a volatile function makes it `VOLATILE`, a query `STABLE`.

### Steps

One pull request each:

1. **done** `CREATE`, `DROP` and storage; the scalar function, row by row for queries; the inlined function.
2. **done** Queries on a batch, with the two paths compared by every test of functions.
3. **done** `CREATE PROCEDURE`, `CALL` from outside and in a body, `OUT` and `INOUT`, defaults, the return code;
   `plducksql_functions()`.
4. **done** The table function; rows from a procedure; `rc := CALL p(..)`.
5. **done** `RETURN QUERY CALL p(..)`; table variables, `SHARED` ones in a procedure. Open: `SHARED` in a function.
6. **done** `ANY` and `VARIADIC`.

## Enforcement & security

- On stock DuckDB whoever may call a macro may call a function or procedure. The body runs with the names of its author;
  there are no users to give it other rights.
- The caller cannot change what a name in the body means by a temporary table or a search path.
- The extension's function behind the macro checks the header and refuses any other text.
- A database with such objects opens without the extension; calling one is then an error, not another result.

## Testing

- sqllogictests per row of the tables and per rule, each function called for one row, for many and with `NULL`.
- Every test of a function with a query runs on both paths, and the answers are compared.
- C++ tests: recursion to the limit, cancellation in a batch, parallel calls with errors; AddressSanitizer and
  ThreadSanitizer.
- Restart of a database file, `EXPORT` and `IMPORT`, DuckLake.
- Table variables: each call sees only its rows, in a batch, in recursion and after an error; more rows than
  `memory_limit` holds.
- Measured: a call for one row and for a million, against a macro and against SQL by hand.

## Alternatives considered

- **The whole function as one `SELECT`**: loops become recursive CTEs and branches a `UNION`. It is the fastest where it
  is possible, and not every body can be written so. It belongs to an optimizer over the procedure plan.
- **A row at a time only**: 41 and 333 times slower in the measurements above.
- **A catalog entry of our own**: DuckDB's list of kinds is closed to extensions.

## Follow-ups

The query of a `FOR` and turns of a loop on a batch, and other rules that rewrite the procedure plan; larger batches;
`EXCEPTION` and transactions; `UPDATE`, `DELETE` and lazy filling of table variables; other `SHARED` variables; code
shared between connections; the contract with a platform.
