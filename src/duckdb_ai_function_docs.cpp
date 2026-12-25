#include "duckdb_ai_function_docs.hpp"

#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

namespace duckdb {
namespace duckdb_ai {

namespace {

struct AiFunctionDocumentation {
	const char *name;
	const char *description;
	const char *example;
	const char *second_example;
};

static const AiFunctionDocumentation AI_FUNCTION_DOCUMENTATION[] = {
    {"ai_complete", "Sends a prompt to a language model and returns the response text.",
     "SELECT ai_complete('Describe DuckDB in one sentence.');",
     "SELECT ai_complete('Say hello', provider := 'ollama', model := 'qwen3.8:27b');"},
    {"ai_chat",
     "Answers a conversation. Takes a list of {role, content} messages, so user text can never pose as another turn.",
     "SELECT ai_chat([{role: 'user', content: 'My order is late.'}], system_prompt := 'You are a support agent.');",
     "SELECT ai_chat(list({role: role, content: content} ORDER BY turn)) FROM messages WHERE conversation_id = 7;"},
    {"ai_chat_stream",
     "Table function: answers a conversation like ai_chat and returns the text in pieces while the model writes it.",
     "SELECT delta FROM ai_chat_stream([{role: 'user', content: 'My order is late.'}]);"},
    {"ai_chat_start",
     "Table function: starts an answer like ai_chat and returns its chat_id at once, to read it with ai_chat_read.",
     "FROM ai_chat_start([{role: 'user', content: 'My order is late.'}]);"},
    {"ai_chat_read",
     "Table function: waits for the next text of an answer that ai_chat_start began, and returns it as one row.",
     "SELECT text, position, finished FROM ai_chat_read('5f0c4c4e6f1c4f438a436a4f3f1f0b5e', position := 0);"},
    {"ai_chat_cancel", "Table function: stops an answer that ai_chat_start began and returns the text so far.",
     "CALL ai_chat_cancel('5f0c4c4e6f1c4f438a436a4f3f1f0b5e');"},
    {"ai_try_complete",
     "Like ai_complete, but returns STRUCT(response, error) so one failed row does not stop the query.",
     "SELECT r.response, r.error FROM (SELECT ai_try_complete(body) AS r FROM tickets);"},
    {"ai_complete_json", "Asks a model for JSON and returns it after checking it is a valid object or array.",
     "SELECT ai_complete_json('Return a JSON object with the keys name and kind for DuckDB');"},
    {"ai_complete_record",
     "Table function: asks a model for one JSON object and returns its fields as typed columns from a JSON Schema.",
     "SELECT * FROM ai_complete_record('Describe DuckDB', "
     "'{\"type\": \"object\", \"properties\": {\"name\": {\"type\": \"string\"}, \"year\": {\"type\": "
     "\"integer\"}}}');"},
    {"ai_extract_record", "Extracts typed fields from each row's text and returns a STRUCT shaped by a JSON Schema.",
     "SELECT ai_extract_record(body, '{\"type\": \"object\", \"properties\": {\"product\": {\"type\": \"string\"}, "
     "\"urgency\": {\"type\": \"integer\"}}}') FROM tickets;"},
    {"ai_decision_plan", "Plans decision batches and estimates their size and cost offline.",
     "SELECT ai_decision_plan(body, {urgent: 'Is it urgent?'}, provider := 'openai') FROM tickets;"},
    {"ai_evaluate_binary", "Evaluates yes/no probabilities against known labels, including coverage and calibration.",
     "SELECT ai_evaluate_binary(actual, probability, 0.8) FROM predictions;"},
    {"ai_estimate_cost", "Estimates USD for one request from catalog rates and token counts, without calling a model.",
     "SELECT ai_estimate_cost('openai', 'gpt-6-luna', 'decision', 1000, 0);"},
    {"ai_decision_request_json", "Previews one decision request as JSON without calling a model.",
     "SELECT ai_decision_request_json('Please refund me', {refund: 'Does the user request a refund?'}, provider := "
     "'ollama');"},
    {"ai_model_catalog", "Lists models, tasks, defaults and published token prices without contacting a provider.",
     "SELECT provider, model FROM ai_model_catalog() WHERE task = 'decision' AND is_default;"},
    {"ai_decide",
     "Answers typed questions with a decision model and returns a STRUCT of choices, scores and yes/no probabilities.",
     "SELECT ai_decide(body, {team: MAP {'billing': 'Payments', 'technical': 'Errors and outages'}}, provider := "
     "'ollama') FROM tickets;",
     "SELECT ai_decide(body, {urgent: MAP {'true': 'Needs action now', 'false': 'Can wait'}}, provider := "
     "'cloudflare', model := 'clef-flash') FROM tickets;"},
    {"ai_jev", "TypeSafe Jev form of ai_decide: typed decisions with up to 32 rows per request.",
     "SELECT ai_jev(body, {team: MAP {'billing': 'Payments', 'other': 'Other'}}) FROM tickets;"},
    {"ai_classify", "Picks exactly one label for each row from the labels you list.",
     "SELECT ai_classify(body, ['billing', 'outage', 'other']) FROM tickets;",
     "SELECT ai_classify(body, 'positive, negative, mixed') FROM reviews;"},
    {"ai_classify_labels", "Picks every label that applies (zero or more) and returns them as a VARCHAR[].",
     "SELECT ai_classify_labels(review, ['shipping', 'pricing', 'quality']) FROM reviews;"},
    {"ai_classify_result",
     "Multi-label classification that returns STRUCT(value, error, metadata) instead of failing the query.",
     "SELECT ai_classify_result(review, ['shipping', 'pricing', 'quality']) FROM reviews;"},
    {"ai_classify_optimized",
     "Classifies with a saved embedding classifier and asks a language model only for uncertain rows.",
     "SELECT ai_classify_optimized(review, classifier) FROM reviews, saved_classifier;"},
    {"ai_build_classifier",
     "Aggregate (experimental): trains a cheap embedding classifier from model-labeled samples for "
     "ai_classify_optimized.",
     "SELECT ai_build_classifier(review, ['positive', 'negative'], optimization := 'minimize_cost') FROM reviews;"},
    {"ai_filter", "Returns true when the text matches a condition written in plain English.",
     "SELECT * FROM reviews WHERE ai_filter(review, 'mentions a shipping problem');"},
    {"ai_score", "Rates how well the text meets a criterion, from 0 to 1.",
     "SELECT ai_score(body, 'reports a production outage') FROM tickets;"},
    {"ai_sentiment", "Labels the sentiment of the text as positive, neutral or negative.",
     "SELECT ai_sentiment(review) FROM reviews;"},
    {"ai_summarize", "Summarizes the text.", "SELECT ai_summarize(body) FROM tickets;"},
    {"ai_translate", "Translates the text into the target language.",
     "SELECT ai_translate(body, 'English') FROM tickets;"},
    {"ai_fix_grammar", "Corrects grammar, spelling and punctuation.", "SELECT ai_fix_grammar('thes is a tst');"},
    {"ai_extract", "Extracts the information you describe from the text and returns it as text.",
     "SELECT ai_extract('Anna is 31 and lives in Rome', 'the age of the person');"},
    {"ai_redact", "Masks personal data, credentials, secrets and payment numbers in the text.",
     "SELECT ai_redact('Contact anna@example.com or +1 555 0100');"},
    {"ai_agg", "Aggregate: sends all text in a group to the model with one instruction and returns one answer.",
     "SELECT product, ai_agg(review, 'List the top three complaints') FROM reviews GROUP BY product;"},
    {"ai_summarize_agg", "Aggregate: summarizes all text values in a group.",
     "SELECT product, ai_summarize_agg(review) FROM reviews GROUP BY product;"},
    {"ai_embed", "Turns text into an embedding vector (DOUBLE[]) for semantic search.",
     "SELECT ai_embed(body) FROM tickets;",
     "SELECT ai_embed('wrong charge', provider := 'ollama', model := 'nomic-embed-text');"},
    {"ai_similarity", "Embeds two texts and returns their cosine similarity, from -1 to 1.",
     "SELECT ai_similarity('refund request', 'I want my money back');"},
    {"ai_rerank", "Asks a language model how relevant a candidate text is to a query, from 0 to 1.",
     "SELECT title FROM docs ORDER BY ai_rerank('how to export to Parquet', body) DESC LIMIT 5;"},
    {"ai_generate_chunks", "Table function: splits text into fixed-size or recursive chunks for embedding.",
     "SELECT * FROM ai_generate_chunks('First paragraph. Second paragraph.', chunk_size := 20);"},
    {"ai_prep_search",
     "Table function: builds RAG-ready chunks with titles, headings and page numbers attached for embedding.",
     "SELECT * FROM ai_prep_search('# Billing' || chr(10) || 'Invoices are sent monthly.', title := 'Guide');"},
    {"ai_parse_document", "Table function: parses a PDF or other file (BLOB) through a remote document parser.",
     "SET VARIABLE pdf = (SELECT content FROM read_blob('document.pdf')); "
     "SELECT * FROM ai_parse_document(getvariable('pdf'), 'application/pdf', 'documents');"},
    {"ai_sql",
     "Writes one read-only DuckDB SELECT that answers a question about your tables and returns it as text.\n"
     "With fix_attempts := N it checks that the SQL binds and lets the model correct bind errors.",
     "SELECT ai_sql('total sales by region');",
     "SELECT ai_sql('total sales by region', include_tables := ['main.sales'], fix_attempts := 2);"},
    {"ai_query_data",
     "Table function: answers a question about your tables by generating a read-only SELECT and running it.\n"
     "With fix_attempts := N it checks that the SQL binds and lets the model correct bind errors.",
     "SELECT * FROM ai_query_data('total sales by region', include_tables := ['main.sales']);"},
    {"ai_explain_sql", "Table function: explains in plain English what a read-only SELECT does.",
     "SELECT * FROM ai_explain_sql('SELECT region, sum(amount) FROM sales GROUP BY ALL');"},
    {"ai_fix_sql",
     "Table function: rewrites a broken query into a working read-only SELECT, or fixes one line with mode := "
     "'line'.\n"
     "Accepts error := with the failure message and fix_attempts := N for bind-verified self-correction.",
     "SELECT * FROM ai_fix_sql('SELEC 42');",
     "SELECT * FROM ai_fix_sql('SELECT amout FROM sales', error := 'column amout not found', fix_attempts := 2);"},
    {"ai_schema_prompt", "Table function: describes your tables and columns as text to give a model context.",
     "SELECT summary FROM ai_schema_prompt(include_tables := ['main.sales']);"},
    {"ai_is_read_only_sql",
     "Returns true when the SQL is exactly one read-only SELECT statement.\n"
     "Pass true as the second argument to also check that the SQL binds against the catalog.",
     "SELECT ai_is_read_only_sql('SELECT 42');"},
    {"ai_validate_read_only_sql",
     "Returns the normalized SQL, or raises an error unless it is exactly one read-only SELECT.\n"
     "Pass true as the second argument to also check that the SQL binds against the catalog.",
     "SELECT ai_validate_read_only_sql('SELECT 42');"},
    {"ai_completion_request_json",
     "Shows the JSON request a completion would send, without calling the provider. Useful for debugging.",
     "SELECT ai_completion_request_json('Say hello', provider := 'openai', model := 'gpt-5.6-luna');"},
    {"ai_embedding_request_json", "Shows the JSON request an embedding would send, without calling the provider.",
     "SELECT ai_embedding_request_json('duck', provider := 'openai', model := 'text-embedding-3-small');"},
    {"ai_provider_call",
     "Sends a provider-native JSON request and returns the full JSON response, for tools, reasoning and streaming.",
     "SELECT ai_provider_call('{\"model\": \"gpt-5.6-luna\", \"messages\": [{\"role\": \"user\", \"content\": "
     "\"Hello\"}]}', provider := 'openai');"},
    {"ai_count_tokens", "Estimates the number of tokens in the text, locally.",
     "SELECT sum(ai_count_tokens(body)) FROM tickets;"},
    {"ai_recommended_batch_size",
     "Suggests how many rows to send per batch to stay under a provider's token and request rate limits.",
     "SELECT ai_recommended_batch_size(200, 100, 100000);"},
    {"ai_provider_base_url", "Returns the default API base URL for a provider.",
     "SELECT ai_provider_base_url('openai');"},
    {"ai_provider_protocol", "Returns the wire protocol the extension uses for a provider.",
     "SELECT ai_provider_protocol('anthropic');"},
    {"ai_usage", "Table function: lists recent model calls with status, latency, tokens and estimated cost.",
     "SELECT function_name, status, total_tokens, estimated_cost_usd FROM ai_usage();"},
    {"ai_usage_summary", "Table function: totals calls, retries, failures, cache hits, tokens and cost per query.",
     "SELECT * FROM ai_usage_summary();"},
    {"ai_usage_totals", "Table function: lifetime provider counters that are kept even after old events are dropped.",
     "SELECT * FROM ai_usage_totals();"},
    {"ai_clear_usage", "Table function: clears recorded usage events and counters.", "SELECT * FROM ai_clear_usage();"},
    {"ai_budget", "Shows the shared model spending limit, reservations and reconciled usage in USD.",
     "SELECT * FROM ai_budget();"},
    {"ai_tenants", "Table function: requests and estimated spend of each tenant since the database was opened.",
     "SELECT tenant, requests, spent_usd FROM ai_tenants() ORDER BY spent_usd DESC;"},
    {"ai_lock_tenant",
     "Pragma: gives this connection a tenant that neither duckdb_ai_tenant nor tenant := can change until it is "
     "closed.",
     "PRAGMA ai_lock_tenant('acme');"},
    {"ai_set_tenant_token",
     "Table function: sets the token that a tenant uses to connect to this Quack server. A NULL token revokes its "
     "access, and a NULL tenant is the owner, who may use every tenant.",
     "CALL ai_set_tenant_token('team-a', 'a-long-random-token');"},
    {"ai_quack_login",
     "Quack authentication hook: accepts the tokens of ai_set_tenant_token and remembers the tenant of the session.",
     "SET GLOBAL quack_authentication_function = 'system.main.ai_quack_login';"},
    {"ai_quack_query",
     "Quack authorization hook: locks the connection of a session to its tenant before the first query runs.",
     "SET GLOBAL quack_authorization_function = 'system.main.ai_quack_query';"},
    {"ai_quack_session",
     "Used by ai_quack_query: locks this connection to the tenant of its Quack session and returns the tenant.",
     "SET VARIABLE ai_tenant = ai_quack_session('session id');"},
    {"ai_cache_stats", "Shows response cache size, hits, misses, shared requests and duplicate inputs.",
     "SELECT * FROM ai_cache_stats();"},
    {"ai_query_cache_stats", "Table function: shows size, hits, misses and evictions of the generated SQL cache.",
     "SELECT * FROM ai_query_cache_stats();"},
    {"ai_clear_cache", "Table function: clears the in-memory response and generated SQL caches.",
     "SELECT * FROM ai_clear_cache();"},
    {"ai_enrich",
     "Table function: runs one AI task over a table and saves results, sending only new, changed or failed rows.",
     "FROM ai_enrich('tickets', key := 'id', input := 'message', task := 'classify', labels := ['billing', "
     "'support'], target := 'ticket_labels');",
     "FROM ai_enrich('docs', key := 'id', input := 'body', task := 'embed', target := 'doc_vectors', dry_run := "
     "true);"},
    {"ai_enrich_jobs",
     "Table function: lists the ai_enrich runs that were started with background := true, with their progress.",
     "SELECT job_id, status, target, finished_calls, calls FROM ai_enrich_jobs();"},
    {"ai_enrich_cancel", "Table function: stops a background run of ai_enrich and keeps the answers it already has.",
     "CALL ai_enrich_cancel('3f0c4c4e-6f1c-4f43-8a43-6a4f3f1f0b5e');"},
    {"ai_config",
     "Table function: shows the provider, model and key source each kind of call uses, without calling it.",
     "SELECT family, ready, provider, model, problem FROM ai_config();", "FROM ai_config(provider := 'openai');"},
    {"ai_secrets", "Table function: lists duckdb_ai secrets with API keys redacted.", "SELECT * FROM ai_secrets();"},
    {"ai_models", "Table function: lists model profiles created with CREATE EXTERNAL MODEL.",
     "SELECT * FROM ai_models();"},
    {"ai_model_prices", "Table function: the built-in per-model token prices used for cost estimates.",
     "SELECT * FROM ai_model_prices() WHERE provider = 'openai';"},
    {"ai_batch_submit", "Uploads a staged OpenAI Batch job and checkpoints its remote ID.",
     "SELECT * FROM ai_batch_submit('nightly');"},
    {"ai_batch_resume", "Polls a saved batch once and imports available terminal results by custom ID.",
     "SELECT * FROM ai_batch_resume('nightly');"},
    {"ai_provision_endpoint",
     "Table function: dry-runs provisioning of a model serving endpoint, or submits it with dry_run := false.",
     "SELECT * FROM ai_provision_endpoint('support_model');"},
    {"ai_endpoint_status", "Table function: returns the status of an endpoint provisioning operation.",
     "SELECT * FROM ai_endpoint_status('operation-id');"},
    {"ai_deprovision_endpoint", "Table function: starts removing a model serving endpoint.",
     "SELECT * FROM ai_deprovision_endpoint('support_model');"},
};

void AttachAiFunctionDocumentation(CreateFunctionInfo &info) {
	auto name = info.GetQualifiedName().Name().GetIdentifierName();
	for (auto &doc : AI_FUNCTION_DOCUMENTATION) {
		if (name == doc.name) {
			FunctionDescription description;
			description.description = doc.description;
			description.examples.emplace_back(doc.example);
			if (doc.second_example) {
				description.examples.emplace_back(doc.second_example);
			}
			info.descriptions.push_back(std::move(description));
			return;
		}
	}
	throw InternalException("Missing documentation entry for AI function %s", name);
}

} // namespace

void RegisterDocumentedFunction(ExtensionLoader &loader, ScalarFunctionSet set) {
	CreateScalarFunctionInfo info(std::move(set));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	AttachAiFunctionDocumentation(info);
	loader.RegisterFunction(std::move(info));
}

void RegisterDocumentedFunction(ExtensionLoader &loader, ScalarFunction function) {
	ScalarFunctionSet set(function.GetName());
	set.AddFunction(std::move(function));
	RegisterDocumentedFunction(loader, std::move(set));
}

void RegisterDocumentedFunction(ExtensionLoader &loader, AggregateFunctionSet set) {
	CreateAggregateFunctionInfo info(std::move(set));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	AttachAiFunctionDocumentation(info);
	loader.RegisterFunction(std::move(info));
}

void RegisterDocumentedFunction(ExtensionLoader &loader, AggregateFunction function) {
	AggregateFunctionSet set(function.GetName());
	set.AddFunction(std::move(function));
	RegisterDocumentedFunction(loader, std::move(set));
}

void RegisterDocumentedFunction(ExtensionLoader &loader, TableFunctionSet set) {
	CreateTableFunctionInfo info(std::move(set));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	AttachAiFunctionDocumentation(info);
	loader.RegisterFunction(std::move(info));
}

void RegisterDocumentedFunction(ExtensionLoader &loader, TableFunction function) {
	TableFunctionSet set(function.GetName());
	set.AddFunction(std::move(function));
	RegisterDocumentedFunction(loader, std::move(set));
}

void RegisterDocumentedFunction(ExtensionLoader &loader, PragmaFunction function) {
	CreatePragmaFunctionInfo info(std::move(function));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	AttachAiFunctionDocumentation(info);
	loader.RegisterFunction(std::move(info));
}

} // namespace duckdb_ai
} // namespace duckdb
