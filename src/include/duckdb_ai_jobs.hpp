#pragma once

#include "duckdb.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb_ai_json.hpp"
#include "duckdb_ai_provider.hpp"
#include "duckdb_ai_tenants.hpp"

#include <set>
#include <unordered_map>

namespace duckdb {
namespace duckdb_ai {

inline string InitBatchJobs(ClientContext &, const FunctionParameters &) {
	return R"SQL(
CREATE TABLE IF NOT EXISTS main.ai_batch_jobs (
    job_key VARCHAR PRIMARY KEY CHECK (trim(job_key) <> ''),
    model VARCHAR NOT NULL CHECK (trim(model) <> ''),
    task VARCHAR NOT NULL CHECK (task IN ('completion','embedding')),
    inputs STRUCT(custom_id VARCHAR, input VARCHAR)[] NOT NULL CHECK (len(inputs) BETWEEN 1 AND 50000),
    status VARCHAR NOT NULL DEFAULT 'staged',
    config_hash VARCHAR,
    input_file_id VARCHAR,
    batch_id VARCHAR,
    results STRUCT(custom_id VARCHAR, "value" VARCHAR, embedding DOUBLE[], error VARCHAR)[],
    updated_at TIMESTAMPTZ NOT NULL DEFAULT current_timestamp
);
)SQL";
}

inline void RegisterJobStorage(ExtensionLoader &loader) {
	CreatePragmaFunctionInfo init(PragmaFunction::PragmaStatement("ai_batch_init", InitBatchJobs));
	FunctionDescription description;
	description.description = "Creates the durable OpenAI Batch job table in the current database.";
	description.examples.emplace_back("PRAGMA ai_batch_init;");
	init.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(init));

	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(R"SQL(
CREATE MACRO ai_batch_results(p_key) AS TABLE
  SELECT j.job_key, j.batch_id, r.custom_id, r.value, r.embedding, r.error, 'openai' AS provider, j.model
  FROM main.ai_batch_jobs j, unnest(j.results) AS rows_out(r)
  WHERE j.job_key = p_key;
CREATE MACRO ai_batch_status() AS TABLE
  SELECT job_key, task, model, batch_id, input_file_id, status, len(inputs) AS submitted_rows,
         results IS NOT NULL AS imported, len(list_filter(results, lambda r: r.error IS NOT NULL)) AS failed_rows,
         config_hash, updated_at
  FROM main.ai_batch_jobs;
CREATE MACRO ai_batch_retry(p_key) AS TABLE
  SELECT j.model, j.task, list(item ORDER BY item.custom_id ASC) AS inputs
  FROM main.ai_batch_jobs j, unnest(j.inputs) AS staged(item)
  WHERE j.job_key = p_key AND item.custom_id IN
    (SELECT custom_id FROM ai_batch_results(p_key) WHERE error IS NOT NULL)
  GROUP BY j.model, j.task
)SQL");
	for (auto &statement : parser.statements) {
		auto &info = statement->Cast<CreateStatement>().info->Cast<CreateMacroInfo>();
		info.SetSchema(Identifier::DefaultSchema());
		info.internal = true;
		info.temporary = true;
		FunctionDescription doc;
		auto name = info.GetFunctionName().GetIdentifierName();
		if (name == "ai_batch_results") {
			doc.description = "Reads imported batch answers and per-input errors without contacting a provider.";
			doc.examples.emplace_back("SELECT * FROM ai_batch_results('nightly');");
		} else if (name == "ai_batch_status") {
			doc.description = "Lists local job checkpoints without uploading or polling.";
			doc.examples.emplace_back("SELECT * FROM ai_batch_status();");
		} else {
			doc.description = "Returns only failed batch inputs for staging under a new job key.";
			doc.examples.emplace_back("SELECT * FROM ai_batch_retry('nightly');");
		}
		info.descriptions.push_back(std::move(doc));
		loader.RegisterFunction(info);
	}
}

//! A single bounded job is checkpointed independently of the caller's SELECT.
//! Only autocommit is supported. Never hold a write transaction across HTTP.
class BatchCheckpoint {
public:
	BatchCheckpoint(ClientContext &context, const string &key_p) : db(OpenHelperConnection(context)), key(key_p) {
		if (!context.transaction.IsAutoCommit()) {
			throw InvalidInputException("Use batch operations in autocommit mode after committing staged inputs");
		}
		auto catalog = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName();
		table = "\"" + StringUtil::Replace(catalog, "\"", "\"\"") + "\".main.ai_batch_jobs";
		auto row = Run(
		    "SELECT model::VARCHAR, task::VARCHAR, inputs::STRUCT(custom_id VARCHAR, input VARCHAR)[], "
		    "status::VARCHAR, input_file_id::VARCHAR, batch_id::VARCHAR, results IS NOT NULL, config_hash::VARCHAR, " +
		        Digest() + " FROM " + table + " WHERE job_key = ?",
		    {Value(key)});
		for (auto index : {0, 1, 2, 3}) {
			if (row->GetValue(index, 0).IsNull()) {
				throw InvalidInputException("Invalid batch checkpoint");
			}
		}
		model = StringValue::Get(row->GetValue(0, 0));
		embedding = StringValue::Get(row->GetValue(1, 0)) == "embedding";
		inputs = row->GetValue(2, 0);
		status = StringValue::Get(row->GetValue(3, 0));
		auto text = [&](idx_t i) {
			auto value = row->GetValue(i, 0);
			return value.IsNull() ? string() : StringValue::Get(value);
		};
		file_id = text(4);
		batch_id = text(5);
		imported = BooleanValue::Get(row->GetValue(6, 0));
		digest = text(8);
		if (digest.empty() || (status != "staged" && text(7) != digest)) {
			throw InvalidInputException("Batch inputs or model changed after submission. Stage a new job key");
		}
	}

	void Execute(CompletionOptions &options, bool submit, const string &recovery_id) {
		if (!recovery_id.empty() && !batch_id.empty() && recovery_id != batch_id) {
			throw InvalidInputException("Remote ID differs from the saved job");
		}
		if (imported || (submit && !batch_id.empty())) {
			return;
		}
		options.model = model;
		if (submit) {
			if (status != "staged" || !file_id.empty()) {
				throw InvalidInputException(
				    "Submission outcome unknown. Use ai_batch_resume to reconcile the saved file ID");
			}
			Value max_requests;
			if (options.client_context->TryGetCurrentSetting("duckdb_ai_max_requests_per_query", max_requests) &&
			    !max_requests.IsNull() && BigIntValue::Get(max_requests) >= 0 && BigIntValue::Get(max_requests) < 2) {
				throw InvalidInputException(
				    "Batch submission needs two HTTP attempts under duckdb_ai_max_requests_per_query");
			}
			auto jsonl = Prepare();
			file_id = UploadBatch(options, jsonl);
			// A competing submitter can upload a file but only one wins the right to create a paid job.
			Run("UPDATE " + table +
			        " SET status='submitting', input_file_id=?, config_hash=?, updated_at=now() "
			        "WHERE job_key=? AND status='staged' AND " +
			        Digest() + "=? RETURNING job_key",
			    {Value(file_id), Value(digest), Value(key), Value(digest)});
		} else {
			if (file_id.empty()) {
				throw InvalidInputException(
				    "No submitted batch ID. Check the saved input_file_id before supplying remote_id");
			}
			if (batch_id.empty()) {
				batch_id = recovery_id.empty() ? FindBatch(options, file_id) : recovery_id;
			}
		}
		auto remote = OpenBatch(options, file_id, embedding, batch_id);
		status = remote.status;
		batch_id = remote.id;
		// Save the remote ID before any result download. Resume can retry a broken download safely.
		Run("UPDATE " + table +
		        " SET batch_id=?, status=?, updated_at=now() "
		        "WHERE job_key=? AND input_file_id=? AND (batch_id IS NULL OR batch_id=?) AND results IS NULL AND " +
		        Digest() + "=? RETURNING job_key",
		    {Value(batch_id), Value(status), Value(key), Value(file_id), Value(batch_id), Value(digest)});
		if (!submit && (status == "completed" || status == "expired" || status == "cancelled" || status == "failed")) {
			auto results = MapResults(DownloadBatch(options, remote, embedding), remote.error);
			Run("UPDATE " + table +
			        " SET results=?, updated_at=now() WHERE job_key=? AND batch_id=? "
			        "AND results IS NULL AND " +
			        Digest() + "=? RETURNING job_key",
			    {std::move(results), Value(key), Value(batch_id), Value(digest)});
			imported = true;
		}
	}

	string model;
	string status;
	string batch_id;
	bool imported = false;

private:
	static string Digest() {
		return "sha256(sha256(model)||sha256(task)||array_to_string(list_transform(inputs, "
		       "lambda x: coalesce(sha256(x.custom_id)||sha256(x.input), 'invalid')),''))";
	}

	unique_ptr<DataChunk> Run(const string &query, vector<Value> values) {
		auto prepared = db.Prepare(query);
		if (prepared->HasError()) {
			throw InvalidInputException("Batch checkpoint unavailable. Run PRAGMA ai_batch_init first. %s",
			                            prepared->GetError());
		}
		auto result = prepared->Execute(values);
		if (result->HasError()) {
			throw InvalidInputException("Batch checkpoint failed: %s", result->GetError());
		}
		if (result->RowCount() != 1) {
			throw InvalidInputException("Unknown batch job or concurrent checkpoint change. Check ai_batch_jobs");
		}
		return result->Fetch();
	}

	string Prepare() const {
		std::set<string> ids;
		string jsonl;
		for (auto &row : ListValue::GetChildren(inputs)) {
			if (row.IsNull()) {
				throw InvalidInputException("Batch inputs cannot be NULL");
			}
			auto &fields = StructValue::GetChildren(row);
			if (fields[0].IsNull() || fields[1].IsNull()) {
				throw InvalidInputException("Batch custom_id and input cannot be NULL");
			}
			auto &id = StringValue::Get(fields[0]);
			auto &input = StringValue::Get(fields[1]);
			if (id.empty() || input.empty() || !ids.insert(id).second) {
				throw InvalidInputException("Batch requires unique nonempty custom_id values and nonempty input");
			}
			auto text = detail::EscapeJsonString(input, true);
			jsonl += "{\"custom_id\":\"" + detail::EscapeJsonString(id, true) + "\",\"method\":\"POST\",\"url\":\"";
			jsonl += embedding ? "/v1/embeddings" : "/v1/chat/completions";
			jsonl += "\",\"body\":{\"model\":\"" + detail::EscapeJsonString(model, true) + "\",";
			jsonl += embedding ? "\"input\":\"" + text + "\"}}\n"
			                   : "\"messages\":[{\"role\":\"user\",\"content\":\"" + text + "\"}]}}\n";
			if (jsonl.size() > 200000000) {
				throw InvalidInputException("Batch exceeds 200 MB. Stage smaller jobs");
			}
		}
		return jsonl;
	}

	Value MapResults(const std::vector<BatchAnswer> &answers, const string &job_error) const {
		std::unordered_map<string, const BatchAnswer *> by_id;
		for (auto &answer : answers) {
			if (!by_id.emplace(answer.id, &answer).second) {
				throw IOException("Duplicate custom_id in provider results");
			}
		}
		auto type = LogicalType::STRUCT({{"custom_id", LogicalType::VARCHAR},
		                                 {"value", LogicalType::VARCHAR},
		                                 {"embedding", LogicalType::LIST(LogicalType::DOUBLE)},
		                                 {"error", LogicalType::VARCHAR}});
		vector<Value> rows;
		for (auto &item : ListValue::GetChildren(inputs)) {
			auto &id = StructValue::GetChildren(item)[0];
			auto match = by_id.find(StringValue::Get(id));
			auto answer = match == by_id.end() ? nullptr : match->second;
			auto error = answer ? answer->error : "Missing batch result" + (job_error.empty() ? "" : ": " + job_error);
			Value text(LogicalType::VARCHAR);
			Value vector_value(LogicalType::LIST(LogicalType::DOUBLE));
			if (answer && error.empty()) {
				if (embedding) {
					vector<Value> values;
					for (auto number : answer->embedding) {
						values.push_back(Value::DOUBLE(number));
					}
					vector_value = Value::LIST(LogicalType::DOUBLE, std::move(values));
				} else {
					text = Value(answer->value);
				}
			}
			rows.push_back(Value::STRUCT(type, {id, std::move(text), std::move(vector_value),
			                                    error.empty() ? Value(LogicalType::VARCHAR) : Value(error)}));
			if (answer) {
				by_id.erase(match);
			}
		}
		if (!by_id.empty()) {
			throw IOException("Unknown custom_id in provider results");
		}
		return Value::LIST(type, std::move(rows));
	}

	Connection db;
	string key;
	string table;
	string file_id;
	string digest;
	Value inputs;
	bool embedding;
};

} // namespace duckdb_ai
} // namespace duckdb
