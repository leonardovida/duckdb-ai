#pragma once

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"

namespace duckdb {
namespace duckdb_ai {

//! Explicit creation keeps LOAD read-only. DuckDB runs the DDL and all later
//! writes in the caller's catalog and transaction, without a second connection.
inline string InitRegistry(ClientContext &, const FunctionParameters &) {
	return R"SQL(
CREATE TABLE IF NOT EXISTS main.ai_prompt_versions (
    prompt_name VARCHAR NOT NULL CHECK (trim(prompt_name) <> ''),
    revision VARCHAR NOT NULL CHECK (trim(revision) <> ''),
    template VARCHAR NOT NULL CHECK (contains(template, '{{input}}')),
    provider VARCHAR NOT NULL CHECK (trim(provider) <> ''),
    model VARCHAR NOT NULL CHECK (trim(model) <> ''),
    model_revision VARCHAR NOT NULL CHECK (trim(model_revision) <> ''),
    dataset VARCHAR NOT NULL CHECK (trim(dataset) <> ''),
    dataset_revision VARCHAR NOT NULL CHECK (trim(dataset_revision) <> ''),
    created_at TIMESTAMPTZ NOT NULL DEFAULT current_timestamp,
    PRIMARY KEY (prompt_name, revision)
);
CREATE TABLE IF NOT EXISTS main.ai_evaluation_samples (
    dataset VARCHAR NOT NULL CHECK (trim(dataset) <> ''),
    dataset_revision VARCHAR NOT NULL CHECK (trim(dataset_revision) <> ''),
    sample_id VARCHAR NOT NULL CHECK (trim(sample_id) <> ''),
    input_text VARCHAR NOT NULL,
    expected VARCHAR NOT NULL,
    PRIMARY KEY (dataset, dataset_revision, sample_id)
);
)SQL";
}

inline void RegisterPromptRegistry(ExtensionLoader &loader) {
	CreatePragmaFunctionInfo init(PragmaFunction::PragmaStatement("ai_init_registry", InitRegistry));
	FunctionDescription description;
	description.description = "Creates persistent prompt and evaluation tables in the current database.";
	description.examples.emplace_back("PRAGMA ai_init_registry;");
	init.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(init));

	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(R"SQL(
CREATE MACRO ai_prompts() AS TABLE
  SELECT *, sha256(concat(sha256(prompt_name), sha256(revision), sha256(template),
                          sha256(provider), sha256(model), sha256(model_revision),
                          sha256(dataset), sha256(dataset_revision))) AS cache_namespace
  FROM main.ai_prompt_versions;
CREATE MACRO ai_prompt(p_name, p_revision, p_input) AS
  replace(coalesce((SELECT _body FROM
    (SELECT prompt_name AS _name, revision AS _revision, template AS _body FROM main.ai_prompt_versions)
    WHERE _name = p_name AND _revision = p_revision), error('Unknown prompt revision')),
    '{{input}}', p_input::VARCHAR);
CREATE MACRO ai_prompt_eval(p_name, p_revision) AS TABLE
  SELECT s.sample_id, s.input_text, s.expected, p.provider, p.model, p.model_revision,
         p.prompt_name, p.revision, p.dataset, p.dataset_revision, p.cache_namespace,
         replace(p.template, '{{input}}', s.input_text) AS prompt
  FROM ai_prompts() p JOIN main.ai_evaluation_samples s USING (dataset, dataset_revision)
  WHERE p.prompt_name = p_name AND p.revision = p_revision
)SQL");
	for (auto &statement : parser.statements) {
		auto &info = statement->Cast<CreateStatement>().info->Cast<CreateMacroInfo>();
		info.SetSchema(Identifier::DefaultSchema());
		info.internal = true;
		info.temporary = true;
		FunctionDescription doc;
		auto name = info.GetFunctionName().GetIdentifierName();
		if (name == "ai_prompts") {
			doc.description = "Lists prompt versions, pinned model and evaluation revisions, and cache namespaces.";
			doc.examples.emplace_back("SELECT * FROM ai_prompts();");
		} else if (name == "ai_prompt") {
			doc.description = "Renders a pinned prompt with literal input text.";
			doc.examples.emplace_back("SELECT ai_prompt('triage', 'v1', body) FROM tickets;");
		} else {
			doc.description = "Prepares the labeled evaluation rows for a prompt revision without calling a model.";
			doc.examples.emplace_back("SELECT * FROM ai_prompt_eval('triage', 'v1');");
		}
		info.descriptions.push_back(std::move(doc));
		loader.RegisterFunction(info);
	}
}

} // namespace duckdb_ai
} // namespace duckdb
