#pragma once

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"

namespace duckdb {
namespace duckdb_ai {

//! The source file and the destination stay in the caller's context. DuckDB
//! enforces access control, catalog selection and transactional visibility.
inline string IngestTraces(ClientContext &context, const FunctionParameters &params) {
	for (auto &value : params.values) {
		if (value.IsNull() || value.ToString().find('\0') != string::npos) {
			throw InvalidInputException("Trace import arguments cannot be NULL or contain NUL");
		}
	}
	auto dest = params.values[0].ToString();
	auto parts = StringUtil::Split(dest, '.');
	if (parts.empty() || parts.size() > 3 || StringUtil::Join(parts, ".") != dest) {
		throw InvalidInputException("Use [catalog.][schema.]table as the trace destination");
	}
	for (auto &part : parts) {
		if (part.empty() ||
		    part.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != string::npos) {
			throw InvalidInputException("Use simple identifiers for the trace destination");
		}
	}
	auto catalog = parts.size() == 3 ? Identifier(parts.front()) : DatabaseManager::GetDefaultDatabase(context);
	auto schema = parts.size() > 1 ? parts[parts.size() - 2] : "main";
	auto table =
	    SQLQuotedIdentifier(catalog) + "." + SQLQuotedIdentifier(schema) + "." + SQLQuotedIdentifier(parts.back());
	auto tenant = params.values[1].ToString();
	auto path = params.values[2].ToString();
	if (tenant.empty() || path.empty()) {
		throw InvalidInputException("Trace import requires a tenant and file path");
	}
	bool content = params.values.size() == 4 && params.values[3].GetValue<bool>();
	string source = "ai_trace_read(" + SQLString(path) + "," + SQLString(tenant) + (content ? ",true)" : ",false)");
	// Lakehouse catalogs do not enforce primary keys. Use one writer per
	// destination there. In native DuckDB, guard against concurrent retries too.
	string create = "CREATE TABLE IF NOT EXISTS " + table + R"SQL( (
    tenant VARCHAR, trace_id VARCHAR, span_id VARCHAR, parent_span_id VARCHAR,
    start_ns BIGINT, end_ns BIGINT, service VARCHAR, operation VARCHAR, provider VARCHAR, model VARCHAR,
    workflow VARCHAR, revision VARCHAR, conversation_hash VARCHAR, input VARCHAR, output VARCHAR,
    status VARCHAR, passed BOOLEAN, input_tokens BIGINT, output_tokens BIGINT, content_hash VARCHAR
)SQL";
	if (Catalog::GetCatalog(context, catalog).IsDuckCatalog()) {
		create += ", PRIMARY KEY(tenant,trace_id,span_id)";
	}
	// A single filtered insert checks stored identities and appends the new ones.
	// Keep the conflict guard on joined rows, outside the join condition.
	return create + "); INSERT INTO " + table + " BY NAME SELECT incoming.* FROM " + source +
	       " incoming LEFT JOIN (SELECT tenant,trace_id,span_id,content_hash FROM " + table +
	       " WHERE tenant=" + SQLString(tenant) + ") " +
	       " saved USING (tenant,trace_id,span_id) WHERE CASE WHEN saved.tenant IS NULL THEN true "
	       "WHEN saved.content_hash IS DISTINCT FROM incoming.content_hash THEN "
	       "error('Conflicting span already stored') ELSE false END;";
}

inline string InitTraceReview(ClientContext &, const FunctionParameters &) {
	return R"SQL(
CREATE TABLE IF NOT EXISTS main.ai_trace_reviews (
    attempt_id UUID PRIMARY KEY DEFAULT uuid(), created_at TIMESTAMPTZ NOT NULL DEFAULT current_timestamp,
    draft_id VARCHAR UNIQUE, tenant VARCHAR NOT NULL, workflow VARCHAR NOT NULL,
    case_id VARCHAR NOT NULL, group_id VARCHAR NOT NULL, trace_id VARCHAR NOT NULL, span_id VARCHAR NOT NULL,
    input VARCHAR NOT NULL, frequency BIGINT NOT NULL, failures BIGINT NOT NULL,
    provider VARCHAR NOT NULL, model VARCHAR NOT NULL, reference_revision VARCHAR NOT NULL,
    instructions VARCHAR NOT NULL, draft VARCHAR, error VARCHAR,
    expected VARCHAR, reviewer VARCHAR, reviewed_at TIMESTAMPTZ,
    CHECK ((draft_id IS NULL) = (error IS NOT NULL)),
    CHECK ((reviewer IS NULL) = (reviewed_at IS NULL)),
    CHECK (reviewer IS NULL OR (trim(reviewer) <> '' AND error IS NULL)),
    CHECK (expected IS NULL OR (trim(expected) <> '' AND reviewer IS NOT NULL))
);
)SQL";
}

inline void RegisterTraces(ExtensionLoader &loader) {
	PragmaFunctionSet imports("ai_trace_ingest");
	imports.AddFunction(PragmaFunction::PragmaCall("ai_trace_ingest", IngestTraces,
	                                               {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));
	imports.AddFunction(PragmaFunction::PragmaCall(
	    "ai_trace_ingest", IngestTraces,
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN}));
	CreatePragmaFunctionInfo ingest(std::move(imports));
	FunctionDescription description;
	description.description =
	    "Imports normalized JSONL spans once per tenant, trace and span ID. Rejects conflicting retries.";
	description.examples.emplace_back("PRAGMA ai_trace_ingest('spans', 'acme', 'spans.jsonl', false);");
	ingest.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(ingest));

	CreatePragmaFunctionInfo init(PragmaFunction::PragmaStatement("ai_init_trace_review", InitTraceReview));
	FunctionDescription review;
	review.description = "Creates the local queue for reference drafts and human reviews.";
	review.examples.emplace_back("PRAGMA ai_init_trace_review;");
	init.descriptions.push_back(std::move(review));
	loader.RegisterFunction(std::move(init));

	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(R"SQL(
CREATE MACRO ai_trace_read(p_path, p_tenant, include_content := false) AS TABLE
WITH batch AS (
    SELECT tenant, lower(trace_id) AS trace_id, lower(span_id) AS span_id, lower(parent_span_id) AS parent_span_id,
           start_ns, end_ns, service, operation, provider, model, workflow, revision,
           IF(include_content, conversation_hash, NULL) AS conversation_hash,
           IF(include_content, input, NULL) AS input, IF(include_content, output, NULL) AS output,
           coalesce(status, 'unset') AS status, passed, input_tokens, output_tokens
    FROM read_json(p_path, format := 'newline_delimited', records := true, auto_detect := false,
        hive_partitioning := false,
        columns := {tenant:'VARCHAR',trace_id:'VARCHAR',span_id:'VARCHAR',parent_span_id:'VARCHAR',
            start_ns:'BIGINT',end_ns:'BIGINT',service:'VARCHAR',operation:'VARCHAR',provider:'VARCHAR',
            model:'VARCHAR',workflow:'VARCHAR',revision:'VARCHAR',conversation_hash:'VARCHAR',
            input:'VARCHAR',output:'VARCHAR',status:'VARCHAR',passed:'BOOLEAN',input_tokens:'BIGINT',output_tokens:'BIGINT'})
), checked AS (
    SELECT b.*, sha256(to_json(b)::VARCHAR) AS content_hash
    FROM batch b
    WHERE CASE
        WHEN NOT coalesce(regexp_full_match(p_tenant,'[!-~]{1,128}'),false) OR tenant IS DISTINCT FROM p_tenant THEN error('Trace tenant mismatch')
        WHEN NOT coalesce(regexp_full_match(trace_id,'[0-9a-f]{32}') AND trace_id != repeat('0',32)
            AND regexp_full_match(span_id,'[0-9a-f]{16}') AND span_id != repeat('0',16),false)
            OR (parent_span_id IS NOT NULL AND (NOT regexp_full_match(parent_span_id,'[0-9a-f]{16}')
                OR parent_span_id IN (span_id,repeat('0',16)))) THEN error('Invalid trace or span ID')
        WHEN start_ns IS NULL OR end_ns IS NULL OR start_ns<=0 OR end_ns<start_ns THEN error('Invalid trace timestamps')
        WHEN status NOT IN ('ok','error','unset') OR input_tokens<0 OR output_tokens<0
            OR (conversation_hash IS NOT NULL AND NOT regexp_full_match(conversation_hash,'sha256:[0-9a-f]{64}'))
            THEN error('Invalid trace metadata')
        ELSE true END
)
SELECT tenant,trace_id,span_id,first(parent_span_id) AS parent_span_id,
       first(start_ns) AS start_ns, first(end_ns) AS end_ns, first(service) AS service,
       first(operation) AS operation, first(provider) AS provider, first(model) AS model,
       first(workflow) AS workflow, first(revision) AS revision,
       first(conversation_hash) AS conversation_hash, first(input) AS input, first(output) AS output,
       first(status) AS status, first(passed) AS passed, first(input_tokens) AS input_tokens,
       first(output_tokens) AS output_tokens, first(content_hash) AS content_hash
FROM checked GROUP BY tenant,trace_id,span_id
HAVING CASE WHEN min(content_hash) != max(content_hash) THEN error('Conflicting copies of a span') ELSE true END;

CREATE MACRO ai_trace_questions(p_table, p_tenant, p_workflow, sample_size := 100,
                                strategy := 'common', since_ns := 0, until_ns := 9223372036854775807) AS TABLE
WITH filtered AS (
    SELECT trace_id, span_id, start_ns, input, conversation_hash, status, passed
    FROM query_table(p_table)
    WHERE tenant = p_tenant AND workflow = p_workflow AND input IS NOT NULL AND trim(input) != ''
      AND start_ns >= since_ns AND start_ns < until_ns
), questions AS (
    SELECT input, sha256(sha256(p_tenant) || sha256(p_workflow) || sha256(input)) AS case_id,
           count(DISTINCT trace_id) AS frequency,
           count(DISTINCT trace_id) FILTER (WHERE passed=false OR status='error') AS failures,
           count(DISTINCT trace_id) FILTER (WHERE passed IS NOT NULL) AS labeled,
           max(start_ns) AS last_seen_ns,
           arg_max(struct_pack(trace_id:=trace_id,span_id:=span_id,conversation_hash:=conversation_hash),
                   (start_ns,trace_id,span_id)) AS example
    FROM filtered GROUP BY input
)
SELECT case_id,input,frequency,failures,labeled,last_seen_ns,example.trace_id AS trace_id,example.span_id AS span_id,
       coalesce(example.conversation_hash, 'trace:' || example.trace_id) AS group_id
FROM questions
WHERE strategy != 'failures' OR failures > 0
ORDER BY CASE strategy WHEN 'common' THEN frequency WHEN 'failures' THEN failures ELSE 0 END DESC, case_id ASC
LIMIT CASE WHEN sample_size BETWEEN 1 AND 10000 AND sample_size=trunc(sample_size) AND strategy IN ('common','failures','uniform')
            AND since_ns >= 0 AND until_ns > since_ns AND trim(p_tenant)!='' AND trim(p_workflow)!=''
      THEN sample_size ELSE error('Expected tenant, workflow, valid time range, size 1 to 10000 and common, failures or uniform') END;

CREATE MACRO ai_trace_summary(p_table,p_tenant,since_ns := 0,until_ns := 9223372036854775807) AS TABLE
SELECT workflow, revision, provider, model, count(*) AS spans, count(DISTINCT trace_id) AS traces,
       countif(status='error') AS errors, count(passed) AS labeled, avg(passed::INTEGER) AS pass_rate,
       quantile_cont((end_ns-start_ns)/1e6,0.95) AS p95_ms, sum(input_tokens) AS input_tokens,
       sum(output_tokens) AS output_tokens, countif(input_tokens IS NULL OR output_tokens IS NULL) AS unmetered
FROM query_table(p_table)
WHERE tenant=p_tenant AND start_ns >= since_ns AND start_ns < until_ns
GROUP BY ALL;

CREATE MACRO ai_trace_drafts(p_table, p_tenant, p_workflow, p_provider, p_model, p_instructions, p_revision,
                             sample_size := 100, strategy := 'common', since_ns := 0, until_ns := 9223372036854775807) AS TABLE
WITH sample AS (
    SELECT *, sha256(case_id || sha256(trim(p_provider)) || sha256(trim(p_model)) ||
                     sha256(p_instructions) || sha256(p_revision)) AS proposed_id
    FROM ai_trace_questions(p_table,p_tenant,p_workflow,sample_size,strategy,since_ns,until_ns)
), pending AS MATERIALIZED (
    SELECT * FROM sample q WHERE NOT EXISTS (
        SELECT 1 FROM main.ai_trace_reviews r WHERE r.draft_id=q.proposed_id
    )
), replies AS MATERIALIZED (
    SELECT *, ai_complete(
        CASE WHEN coalesce(trim(p_provider),'')='' OR coalesce(trim(p_model),'')='' OR lower(trim(p_model))='auto'
                  OR coalesce(trim(p_instructions),'')='' OR coalesce(trim(p_revision),'')=''
             THEN error('Specify a reference provider, model, instructions and revision')
             ELSE input END,
        provider := trim(p_provider), model := trim(p_model), system_prompt := p_instructions,
        cache := false, log_sample_rate := 0, return_result := true) AS reply
    FROM pending
)
SELECT IF(reply.error IS NULL AND trim(reply.value)!='', proposed_id, NULL) AS draft_id, p_tenant AS tenant, p_workflow AS workflow,
       case_id, group_id, trace_id, span_id, input, frequency, failures,
       trim(p_provider) AS provider, trim(p_model) AS model, p_revision AS reference_revision,
       p_instructions AS instructions, reply.value AS draft,
       CASE WHEN reply.error IS NOT NULL THEN reply.error
            WHEN coalesce(trim(reply.value),'')='' THEN 'Empty reference answer' END AS error
FROM replies;

CREATE MACRO ai_trace_cases(p_tenant, p_workflow, p_revision) AS TABLE
SELECT case_id, group_id, input, expected, 'verified' AS label_source, trace_id, span_id, draft_id,
       reviewer, reviewed_at
FROM main.ai_trace_reviews
WHERE tenant=p_tenant AND workflow=p_workflow AND reference_revision=p_revision AND error IS NULL
  AND reviewed_at IS NOT NULL AND reviewer IS NOT NULL AND expected IS NOT NULL
QUALIFY CASE WHEN count(*) OVER (PARTITION BY case_id)>1 THEN error('Multiple approved labels for one case and revision')
             ELSE true END;
)SQL");
	for (auto &statement : parser.statements) {
		auto &info = statement->Cast<CreateStatement>().info->Cast<CreateMacroInfo>();
		info.SetSchema(Identifier::DefaultSchema());
		info.internal = true;
		info.temporary = true;
		auto name = info.GetFunctionName().GetIdentifierName();
		FunctionDescription doc;
		if (name == "ai_trace_read") {
			doc.description = "Reads normalized JSONL spans for one tenant, dropping input, output and conversation "
			                  "hashes by default.";
			doc.examples.emplace_back("SELECT * FROM ai_trace_read('spans.jsonl', 'acme');");
		} else if (name == "ai_trace_questions") {
			doc.description =
			    "Samples common, failed or uniformly hashed unique questions for one tenant and workflow.";
			doc.examples.emplace_back("SELECT * FROM ai_trace_questions('spans', 'acme', 'support');");
		} else if (name == "ai_trace_summary") {
			doc.description = "Summarizes span latency, errors, observed outcomes and token usage.";
			doc.examples.emplace_back("SELECT * FROM ai_trace_summary('spans', 'acme');");
		} else if (name == "ai_trace_drafts") {
			doc.description = "Sends missing questions to an explicit reference model for human review.";
			doc.examples.emplace_back(
			    "INSERT INTO main.ai_trace_reviews BY NAME SELECT * FROM ai_trace_drafts('spans', 'acme', 'support', "
			    "'openai', 'gpt-6-luna', 'Classify the request', 'v1');");
		} else {
			doc.description = "Reads independently reviewed labels for a tenant, workflow and reference revision.";
			doc.examples.emplace_back("SELECT * FROM ai_trace_cases('acme', 'support', 'v1');");
		}
		info.descriptions.push_back(std::move(doc));
		loader.RegisterFunction(info);
	}
}

} // namespace duckdb_ai
} // namespace duckdb
