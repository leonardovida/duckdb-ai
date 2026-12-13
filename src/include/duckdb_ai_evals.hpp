#pragma once

#include "duckdb.hpp"
#include "duckdb_ai_provider.hpp"

namespace duckdb {
namespace duckdb_ai {

//! A route pins the exact template, decision threshold and provider options used in the trial.
struct EvalRoute {
	CompletionOptions options;
	string prompt;
	double threshold = 0.5;
	bool decision = false;
};

struct EvalPrediction {
	CompletionResult result {};
	double probability = -1;
};

//! Bridge to the existing provider, question serializers and bounded executor.
CompletionOptions EvalOptions(ClientContext &context, const string &provider, const string &model, bool decision);
EvalPrediction Predict(const EvalRoute &route, const string &input);
void RunTrialTasks(const CompletionOptions &options, idx_t count, const std::function<void(idx_t)> &callback);
string EvalText(const Value &value);
bool EvalJsonMatches(const string &expected, const string *actual);
double EvalCost(const ProviderConfig &config, const CompletionOptions &options, const CompletionResult &result);
ProviderConfig DescribeEvalProvider(const CompletionOptions &options);

//! Resolves at execution time, once per statement, even for prepared statements.
EvalRoute ResolveAutoRoute(ClientContext &context, const string &name, const string &decision_question = "",
                           const string &run_id = "");
void RegisterEvals(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
