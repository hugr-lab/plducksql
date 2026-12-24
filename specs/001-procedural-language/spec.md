# Spec 001: the procedural language

- **Status**: draft
- **Date**: 2026-12-24
- **Author**: Vladimir Gribanov

## Summary

`plducksql` gives DuckDB procedures, functions and anonymous blocks with variables, loops, error handling and
transactions. It is an ordinary extension on stock DuckDB. This spec records what the repository starts from; every
part of the language lands with a spec of its own, when something needs it.

## Problem

DuckDB has macros, and nothing for a sequence of statements: parameterised ETL, maintenance jobs and ported T-SQL or
PL/pgSQL procedures need a program outside the database.

## Design

- **The language** is PL/pgSQL plus extensions (parallel branches, asynchronous steps, named transactions). Other
  dialects are front ends that produce the same procedure code: T-SQL's belongs to the `tsql` extension.
- **Execution**: a procedure is compiled to flat code - assign, run, jump, cursor, emit, call, try, fork, transaction -
  and an executor walks it. Every SQL statement in it is a normal DuckDB plan, planned when control reaches it, within
  DuckDB's memory limit and threads.
- **Vectorised**: the unit of work is a batch of up to 2048 calls. A variable is a column, a call is a row, and control
  flow splits and merges lists of rows. `CALL` is a batch of one.
- **Three kinds of objects**: a scalar function (one value, reads only), a table function (`RETURNS TABLE`, reads
  only) and a procedure (`CALL`, may write, may have `OUT` parameters). One name cannot stand for two kinds.
- **Names**: a variable that has the name of a column in the same statement is an error, never a silent choice.
- **Transactions**: a procedure runs in its caller's transaction. DuckDB has no savepoints, so a handler cannot undo
  part of the writes; a step that needs its own commit runs in a transaction the body names.
- **Table variables** are lazy unless the body asks for `MATERIALIZED`, `ASYNC` or `STREAM`.

## Enforcement & security

- The rights to a procedure are checked at the call. Its body runs on the physical catalogs with its author's names, as
  a view does.
- The extension reaches into DuckDB's internal C++ API: that layer stays small and in one place, and is checked at every
  version bump.

## Testing

sqllogictests for the language, C++ tests for the executor (cancellation, errors in parallel steps, recursion), and
measurements against the same work in plain SQL.

## Alternatives considered

- **One statement out of the whole procedure** (CTEs, `LATERAL`): DuckDB allows no writes in a recursive CTE and no DDL
  in any; it remains an optimisation for bodies that only read.
- **An interpreter over a second connection**: a procedure could not be part of a query, nor see its caller's
  transaction.
- **A fork of DuckDB**: no.

## Follow-ups

The first feature spec: which statements come first, and for whom.
