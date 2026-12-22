#pragma once

#include "duckdb.hpp"
#include "duckdb_ai_provider.hpp"

namespace duckdb {
namespace duckdb_ai {

//! One value of the task option: the row function that runs, and the option that fills its second argument.
struct EnrichTask {
	const char *name;
	const char *function;
	//! Option holding the second argument, or null when the function takes only the input.
	const char *argument;
	//! The second argument comes first, as in ai_rerank(query, candidate).
	bool argument_first;
	//! Price list: completion, embedding or decision.
	const char *pricing;
};

const std::vector<EnrichTask> &EnrichTasks();

//! What the calls of a run will use, resolved like a direct call would be.
struct EnrichRoute {
	ProviderCheck check;
	//! Resolved options that change the answer, such as temperature. Transport options are left out.
	string fingerprint;
	//! Requests in flight at once.
	idx_t concurrency = 1;
};

//! Implemented next to the option and secret handling in duckdb_ai_extension.cpp.
EnrichRoute ResolveEnrichRoute(ClientContext &context, const string &function,
                               const vector<std::pair<string, Value>> &options);
bool IsAiCallOption(const string &name);

//! ai_enrich without its call options, which duckdb_ai_extension.cpp adds from the shared option list.
TableFunction EnrichFunction();

} // namespace duckdb_ai
} // namespace duckdb
