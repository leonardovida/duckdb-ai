#pragma once

#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/pragma_function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {
namespace duckdb_ai {

//! Registers a function with its description and examples from the table in duckdb_ai_function_docs.cpp. That text is
//! what duckdb_functions() and the community extension page show. A function without an entry fails at load.
void RegisterDocumentedFunction(ExtensionLoader &loader, ScalarFunctionSet set);
void RegisterDocumentedFunction(ExtensionLoader &loader, ScalarFunction function);
void RegisterDocumentedFunction(ExtensionLoader &loader, AggregateFunctionSet set);
void RegisterDocumentedFunction(ExtensionLoader &loader, AggregateFunction function);
void RegisterDocumentedFunction(ExtensionLoader &loader, TableFunctionSet set);
void RegisterDocumentedFunction(ExtensionLoader &loader, TableFunction function);
void RegisterDocumentedFunction(ExtensionLoader &loader, PragmaFunction function);

} // namespace duckdb_ai
} // namespace duckdb
