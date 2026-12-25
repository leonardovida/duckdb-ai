#pragma once

#include "duckdb/function/function.hpp"

#include <string>

namespace duckdb {
class ExtensionLoader;

namespace duckdb_ai {

//! What DuckDB keeps about a call of a function that sends requests to a model.
struct ModelCallData : public FunctionData {
	//! Returns the ID that the usage events of this call have. Copies of the call share it.
	virtual const std::string &QueryId() const = 0;
};

//! Registers the rules that change query plans so that fewer rows cost a model call.
void RegisterOptimizer(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
