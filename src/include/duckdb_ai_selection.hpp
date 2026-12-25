#pragma once

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"

namespace duckdb {
namespace duckdb_ai {

//! Expand the comparison into a DuckDB plan. Materialize the input once and
//! let the engine parallelize and spill aggregates over the threshold sweep.
inline void RegisterModelSelection(ExtensionLoader &loader) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(R"SQL(
CREATE MACRO ai_select_model(prediction_table, min_coverage := 1.0, min_recall := 0.0, min_specificity := 0.0, min_accuracy := 0.0, thresholds := [0.5]) AS TABLE
WITH predictions AS MATERIALIZED (
    SELECT sample_id, provider::VARCHAR AS provider, model::VARCHAR AS model, batch_size::INTEGER AS batch_size,
           actual::BOOLEAN AS actual, probability::DOUBLE AS p, cost_usd::DOUBLE AS usd
    FROM query_table(prediction_table)
), checked AS MATERIALIZED (
    SELECT CASE
        WHEN count(*) != count(sample_id) OR count(*) != count(actual) THEN error('Each sample needs an ID and a label')
        WHEN countif(coalesce(trim(provider), '') = '' OR coalesce(trim(model), '') = '' OR coalesce(batch_size, 0) < 1) > 0
            THEN error('Specify provider, model and positive batch_size')
        WHEN countif(p NOT BETWEEN 0 AND 1 OR NOT isfinite(p)) > 0 THEN error('Probability must be between 0 and 1')
        WHEN countif(usd < 0 OR NOT isfinite(usd)) > 0 THEN error('Cost must be finite and nonnegative')
        WHEN count(*) != count(DISTINCT (provider, model, batch_size, sample_id)) THEN error('Duplicate prediction for sample')
        WHEN count(DISTINCT (sample_id, actual)) != count(DISTINCT sample_id) THEN error('Conflicting labels for sample')
        WHEN NOT coalesce(min_coverage BETWEEN 0 AND 1 AND min_recall BETWEEN 0 AND 1 AND
                          min_specificity BETWEEN 0 AND 1 AND min_accuracy BETWEEN 0 AND 1, false)
            THEN error('Quality limits must be between 0 and 1')
        WHEN coalesce(len(thresholds), 0) = 0 OR len(thresholds) != list_count(thresholds)
             OR list_min(thresholds) < 0 OR list_max(thresholds) > 1 THEN error('Specify thresholds between 0 and 1')
        ELSE count(DISTINCT sample_id) END AS labelled,
        count(DISTINCT sample_id) FILTER (WHERE actual) AS positives
    FROM predictions
), scores AS (
    SELECT provider, model, batch_size, threshold,
           count(p) AS answered, countif(actual AND p >= threshold) AS tp,
           countif(NOT actual AND p < threshold) AS tn,
           count(*) - count(usd) AS unpriced, sum(usd) AS total_cost
    FROM predictions CROSS JOIN (SELECT DISTINCT unnest(thresholds)::DOUBLE AS threshold)
    GROUP BY ALL
), metrics AS (
    SELECT provider, model, batch_size, threshold, labelled, answered, tp + tn AS correct,
           answered / labelled AS coverage, (tp + tn) / nullif(answered, 0) AS accuracy,
           tp / nullif(positives, 0) AS recall, tn / nullif(labelled - positives, 0) AS specificity,
           IF(unpriced = 0, total_cost, NULL) AS cost_usd,
           IF(unpriced = 0, total_cost / nullif(tp + tn, 0), NULL) AS cost_per_correct_usd
    FROM scores CROSS JOIN checked
), assessed AS (
    SELECT *, CASE WHEN cost_usd IS NULL THEN 'missing cost'
                   WHEN NOT isfinite(cost_usd) THEN 'cost overflow'
                   WHEN coverage < min_coverage THEN 'coverage'
                   WHEN correct = 0 OR accuracy < min_accuracy THEN 'accuracy'
                   WHEN min_recall > 0 AND coalesce(recall, -1) < min_recall THEN 'recall'
                   WHEN min_specificity > 0 AND coalesce(specificity, -1) < min_specificity THEN 'specificity'
              END AS rejected_by
    FROM metrics
)
SELECT *, rejected_by IS NULL AND row_number() OVER (
    ORDER BY rejected_by IS NOT NULL ASC, cost_per_correct_usd ASC, correct DESC, provider ASC, model ASC,
             batch_size ASC, threshold ASC
) = 1 AS selected
FROM assessed
ORDER BY selected DESC, rejected_by IS NOT NULL ASC, cost_per_correct_usd ASC NULLS LAST, correct DESC, provider ASC,
         model ASC, batch_size ASC, threshold ASC
)SQL");
	auto &info = parser.statements.at(0)->Cast<CreateStatement>().info->Cast<CreateMacroInfo>();
	info.SetSchema(Identifier::DefaultSchema());
	info.internal = true;
	info.temporary = true;
	FunctionDescription description;
	description.description = "Selects the lowest cost per correct binary prediction subject to quality constraints.";
	description.examples.emplace_back(
	    "SELECT * FROM ai_select_model('predictions', min_recall := 0.9) WHERE selected;");
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(info);
}

} // namespace duckdb_ai
} // namespace duckdb
