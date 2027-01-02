# Spec 006: the steps of a body as nodes of DuckDB's plan

- **Status**: draft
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
- **What a node says of itself**: the variables that it reads and sets, with their types; the tables that it reads and
  writes; whether it may leave the order of the steps (`EXIT`, `RETURN`, `RAISE`). Where that is not known, as for
  `EXECUTE`, `CALL` or a function that may write, it says so, and a rewriter has to leave the node in its place.
- `EXPLAIN DO $$ .. $$` shows the nodes after all optimizers, with the text of each query.

### How it runs

- The executor of today stays. The root turns the physical nodes into its flat program, so a block that nobody has
  changed runs as it does now.
- **A physical operator of somebody else is one step of that program.** It gets a frame through which it reads and sets
  variables, runs a leaf, and starts several leaves that only read. Those are planned one after the other and run at
  the same time, in the transaction of the block. They see its uncommitted rows, and the error of the first in the
  order of the text is the one that is raised.
- Steps that write keep their order: each sees what the one before it has written.

### The contract

- One header, `pl_operators.hpp`, with the kinds of nodes, what they say of themselves and the frame. Like DuckDB's own
  interface it holds for one commit of DuckDB and one version of this extension. The root carries that version, and a
  rewriter that was built for another one leaves the plan alone.
- **A rewriter keeps the meaning**: the same rows, errors, `FOUND` and `ROW_COUNT`. Nothing checks that, as with any
  optimizer of DuckDB.
- `SET plducksql_optimizer = false` hides the nodes from all rewriters, to find out which one is wrong.

### Procedures and functions

Their bodies become the same nodes and go through the same rewriters when they are compiled. What is kept for later
calls is the result. A function runs for a batch of rows at once: a step of somebody else says whether it can, and
otherwise its function runs a row at a time.

### The first rewriter

It comes with this extension and uses nothing but the contract: a `FOR` over a query whose body is one
`INSERT .. VALUES` becomes `INSERT .. SELECT`. Not when the query reads the table that is written, when a value calls
a volatile function, or when a handler around the loop catches an error: the rows before it would stay today.

### Steps

1. Nodes for `DO`, logical and physical, over the executor of today; `EXPLAIN`; a test for a remote database.
2. The frame and steps of somebody else; a test extension with a rewriter and an operator of its own.
3. Procedures and functions.
4. The rewriter of `FOR`.

## Enforcement & security

- A platform ([spec 005](../005-walk-and-dynamic-sql/spec.md)) checks the tree before there is a plan, and nothing of
  that changes. A rewriter is code in the process, installed by an administrator, and is trusted as any optimizer is. It
  only gets statements that the platform has already rewritten.
- The finished text of an `EXECUTE` is checked when it is reached, before its nodes are made.

## Testing

- All tests of the language, with the nodes and with `plducksql_optimizer = false`: the same answers.
- An extension in the tests, a file of its own, that folds a loop and runs two reads at the same time; in a transaction
  with uncommitted rows, a temporary table and an attached database, and with errors in both.
- A toy remote database that records what it is sent: a query of a body, with variables and in a loop, arrives whole.
- Speed: a `DO` of one statement and one of 50 `IF`, against the version before.
- AddressSanitizer and ThreadSanitizer.

## What was measured

A prototype with nodes for blocks, assignments, queries and `FOR`:

- DuckDB's optimizers and its check of plans leave the nodes alone.
- Two reads at the same time gain nothing, 41 to 43 ms against 44, when each of them uses all cores by itself.
- The nodes cost nothing that can be seen in a block of one statement, 90 µs, and about 0.4 ms in one of 50 `IF`, which
  takes 1.4 ms. Step 1 has to find out where that goes.
- ThreadSanitizer and AddressSanitizer find nothing in reads at the same time, with functions, macros and a file.

Not tried: a remote database behind the nodes, functions and procedures, a rewriter in a file of its own.

## Alternatives considered

- **Rules over the plan of this extension**, with a registry of its own: another mechanism beside the one DuckDB has,
  which every extension would have to learn.
- **All queries bound before the block runs**: not possible for a table that the block creates.
- **Each query as a pipeline of one DuckDB plan**: an error stops a whole plan, so nothing could be caught, and a plan
  runs once, without turns.

## Follow-ups

Rewriters for independent reads and for more kinds of loops; `FOR` turns at the same time. Several row sets and
messages are spec 007.
