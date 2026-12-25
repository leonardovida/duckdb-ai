#pragma once

#include <string>

namespace duckdb {
namespace duckdb_ai {

//! A response_schema in the form that one provider accepts.
struct ProviderSchema {
	std::string json;
	//! Whether the provider can guarantee the format ("strict").
	bool strict = true;
};

//! Providers answer parts of JSON Schema with HTTP 400, each other parts. Forbids unlisted properties where the schema
//! does not mention them, and moves limits that this provider rejects to the description, where the model still reads
//! them. Functions that validate a reply use the schema as written.
ProviderSchema SchemaForProvider(const std::string &provider, const std::string &model, const std::string &schema);

} // namespace duckdb_ai
} // namespace duckdb
