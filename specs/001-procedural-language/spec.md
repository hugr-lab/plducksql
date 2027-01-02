# Spec 001: the procedural language

- **Status**: accepted
- **Date**: 2026-12-25
- **Author**: Vladimir Gribanov

## Summary

`plducksql` gives DuckDB procedures, functions and anonymous blocks with variables, loops, error handling and
transactions. It is an ordinary extension on stock DuckDB. This spec records the decisions every part of the language
shares; each part lands with a spec of its own, when something needs it.

## Problem

DuckDB has macros, and nothing for a sequence of statements: parameterised ETL, maintenance jobs and ported T-SQL or
PL/pgSQL procedures need a program outside the database.

## Design

### The language

One language: PL/pgSQL plus extensions (parallel branches, asynchronous steps, named transactions). There is no
`LANGUAGE` clause. Another dialect is a front end in its own extension that produces the same tree; T-SQL's belongs to
`tsql`. When in doubt, the language does what PL/pgSQL does, and leaves out what nobody needs yet.

- **Loops** follow PL/pgSQL: `LOOP`, `WHILE`, `FOR .. IN <query>`, labels, `EXIT` and `CONTINUE` with a label and
  `WHEN`, cursors with `OPEN`, `FETCH` and `CLOSE`. T-SQL's `WHILE`, `BREAK`, `CONTINUE` and cursors translate to these.
- **`FOR` has one form, over a query.** Numbers come from `FOR i IN FROM range(1, 4)`, a list from `unnest`. There is no
  `FOR i IN 1..3`, `REVERSE`, `BY` or `FOREACH`: a known difference from PL/pgSQL.
- **`FOUND` and `ROW_COUNT`** tell what the last statement did. T-SQL's `@@ROWCOUNT` and `@@FETCH_STATUS` need them
  too.
- **Assignment** is how a query fills variables: `x := SELECT ..`, and `(a, b) := (SELECT ..)` for several, as in
  SQL's `UPDATE .. SET (a, b) = (SELECT ..)`. No row gives `NULL`, more than one is an error, and
  `FOUND` tells no row from a `NULL`. There is no `SELECT INTO`: a known difference from PL/pgSQL.
- **Blocks** of the extensions close with their own word, as `END IF` does: `END PARALLEL`, `END ASYNC`,
  `END TRANSACTION`, `END AT`.
- **Reserved in a body only**: `LOOP` and `BEGIN`. A column of that name is quoted or qualified.
- **Names**: a variable that has the name of a column in the same statement is an error, never a silent choice.
- **Table variables** are lazy unless the body asks for `MATERIALIZED`, `ASYNC` or `STREAM`.
- **Dynamic SQL** is `EXECUTE <text> [USING ..]`, alone or on the right of an assignment: values go
  through `USING`, names through `quote_ident`.

### Objects

| Object | Gives | Called in | Writes |
| --- | --- | --- | --- |
| scalar function | one value | any expression | no |
| table function, `RETURNS TABLE` | rows | `FROM` | no |
| procedure | rows, or one row of its `OUT` parameters, or nothing | `CALL` | yes |

- One name is one object: a function and a procedure cannot share it.
- **No overloading.** A parameter of type `ANY` takes a value of any type, and a last `VARIADIC` parameter any number
  of values. A body with `ANY` is fully checked at the call, when the types are known.
- **`OUT` and `INOUT`** belong to procedures; a function returns a `STRUCT` instead. An `INOUT` parameter may have a
  default. `CALL` refuses a procedure that has both `OUT` parameters and rows, as it has one result to give.
- **`RETURN n`** in a procedure sets its return code, 0 by default. `CALL` does not show it.
- A parameter with a default may stand before a required one; the required one is then passed by name.
- **Volatility** follows from the body unless the author writes `IMMUTABLE`, `STABLE` or `VOLATILE`.
- **Inlining.** A function of a single `RETURN` that is not `VOLATILE` becomes a plain DuckDB macro, if the macro means
  the same ([spec 003](../003-functions-and-procedures/spec.md) has the conditions). Its arguments are
  cast to the declared types. Known difference: a volatile argument, as in `f(random())`, may be computed more than
  once. Speed is the reason: in the prototype 100 million calls of `x * 2 + 1` took 0.2 s inlined and 1.7 s in the
  executor (8 threads, Apple silicon).

These rules cover a remote procedure call of SQL Server: its `OUTPUT` parameter is an `INOUT` with a default, its
return status is the return code. Rows together with `OUTPUT` reach a client only through a driver above the
connection, such as the TDS door of `tsql`, which comes with a spec of its own.

### The tree

The parser gives a typed tree, and it is the contract between front ends, the compiler and a platform:

- **a node for a procedure or function** (name, parameters, result, options, body) and **a node for an anonymous
  block**;
- their children are the statements of the body: queries, DML, DDL, `CALL`, assignments, `IF`, loops, handlers,
  branches, transactions, nested blocks;
- the leaves are DuckDB's own parsed statements, expressions and types. Each is readable by itself: a reference to a
  variable is marked as one, so nobody takes it for a column or a table.

**Text is read by DuckDB's PEG parser only.** The language is a set of rules on top of DuckDB's grammar. Queries,
expressions, types and names are DuckDB's own rules and transformers, unchanged but for the two reserved words and
the transaction statements, which a body does not have as such. No code of ours scans, splits or rewrites the text, and
DuckDB's tokenizer is used as it is.

A platform walks the tree recursively before anything runs: it checks rights to tables and functions and replaces a
query with its own version. A query that follows a change of the catalog or of the rights in the same block may be
decided when its turn comes. The compiler reads only the tree, so what the walk did not reach cannot run. The text of
a dynamic statement is known only when it runs; it is a node too, and goes through the same check at that moment.

### Execution

**DuckDB's core does the work on data; the extension only decides what runs next.**

- From the tree each query becomes a DuckDB plan: its binder, optimizer, vectorised operators, task scheduler and
  memory limit. An expression without a query runs in DuckDB's `ExpressionExecutor`. There is no evaluator and no
  thread pool of our own.
- **The procedure plan.** The tree becomes a plan of the extension's own nodes: `BLOCK`, `ASSIGN`, `RUN`, `IF`, `LOOP`,
  `EXIT`, `CALL`, `TRY`, `TRANSACTION`, and more as features need them. A `RUN` holds a DuckDB plan. The plan can be
  shown, and rewritten before it runs: neighbouring `RUN` nodes merged, for one.
- The caller's plan sees a single operator, `PROC_CALL`, that drives these nodes. They are not operators of one DuckDB
  plan: an error stops a whole DuckDB executor, so what `TRY` guards needs its own; a plan has one transaction; an
  `EXIT` leaves the middle of a query; a recursive CTE, DuckDB's own loop, refuses writes. A loop that only reads may
  become DuckDB pipelines later.
  [Spec 006](../006-plan-nodes/spec.md) changes how they are shown to DuckDB: as operators below one source, which
  other extensions may rewrite. How they run stays.
- The executor runs the nodes as flat code with jumps, so deep recursion does not use up the thread's stack.
- **Vectorised**: the unit of work is DuckDB's `DataChunk`, a batch of up to 2048 calls. A variable is a column, a call
  is a row, and control flow splits and merges lists of rows. A query runs once for the batch where its meaning allows
  it. `CALL` is a batch of one.
- The body is not one plan: a query is planned when control reaches it, since an earlier one may have created its
  table. Where the answer stays the same, parts are merged into one plan: neighbouring lazy steps, and an inlined
  function with its caller's query.

### Errors and transactions

- `EXCEPTION WHEN` takes PostgreSQL's condition names and `SQLSTATE` codes
  ([spec 004](../004-errors-and-transactions/spec.md)). `FINALLY` is left for later.
- A procedure runs in its caller's transaction. DuckDB has no savepoints, so a handler cannot undo part of the writes: a
  failed **read** can be caught anywhere, a failed **write** only at the border of its transaction.
- A step that needs its own commit runs in a transaction that the body names, on a connection of its own. Data goes in
  with `USING` and comes out with `INTO`.

### Storage

A procedure or function is stored as a DuckDB macro that carries its text (an inlined function is just the macro): it
lives in the database file and in DuckLake, is transactional and is exported. The price is that DuckDB's catalog shows
it as a macro, and that it can be called only with the extension loaded, unless it is inlined.

## Enforcement & security

- **A stored body** belongs to its author: its names are looked up on the author's search path, past the caller's
  temporary objects. The platform checks the right to call it; the body runs on the physical catalogs, as a view does.
- **An anonymous block** belongs to its caller: the caller's names and rights. Under a platform every statement of
  the block is decided as if it were sent alone, by the walk of the tree. A block the platform cannot read does not run.
- **Dynamic SQL** in a stored body has the author's rights, so text built from arguments is an injection risk. A name in
  such text never opens a file: files are read by an explicit function.
- Stock DuckDB has no users: without a platform nothing is checked.
- **Tied to the DuckDB version**, kept small and in one place, checked at every bump: the internal C++ API, two private
  fields that let a step share its caller's transaction, and the kinds of errors that are told apart by message text.

## Testing

sqllogictests for the language, each body run as a batch and call by call with the same answer; C++ tests for the walk
of the tree and for the executor (cancellation, errors in parallel steps, recursion); measurements against the same
work in plain SQL.

## Alternatives considered

- **One statement out of the whole procedure** (CTEs, `LATERAL`): DuckDB allows no writes in a recursive CTE and no
  DDL in any; it remains an optimisation for bodies that only read.
- **An interpreter over a second connection**: a procedure could not be part of a query, nor see its caller's
  transaction.
- **Overloading**: resolution by type makes calls strict once there are two variants; `ANY` and `VARIADIC` cover the
  need with one honest signature.
- **A fork of DuckDB**: no.

## Follow-ups

The first feature spec: which statements come first, and for whom.
