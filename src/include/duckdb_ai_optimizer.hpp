#pragma once

namespace duckdb {
class ExtensionLoader;

namespace duckdb_ai {

//! Registers the rules that change query plans so that fewer rows cost a model call.
void RegisterOptimizer(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
