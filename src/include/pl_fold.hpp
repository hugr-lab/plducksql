#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ExtensionLoader;
class OptimizerExtension;
} // namespace duckdb

namespace plducksql {

//! Whether it is the rewriter below: the nodes are not worth making for a body that it has nothing to do in
bool IsPlFold(const OptimizerExtension &extension);

//! Whether the body has a FOR over a query with a single INSERT in it
bool HasInsertLoop(PlBlock &block);

//! The first rewriter: FOR r IN query LOOP INSERT INTO t VALUES (r.a); END LOOP becomes INSERT INTO t SELECT a FROM
//! (query). It uses nothing but pl_operators.hpp
void RegisterPlFold(ExtensionLoader &loader);

} // namespace plducksql
