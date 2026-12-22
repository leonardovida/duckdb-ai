#pragma once

#include "duckdb/common/types.hpp"
#include "yyjson.hpp"

#include <memory>
#include <string>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

//! Null-safe helpers for reading provider JSON. Lookups on a missing or differently typed value return nullptr or
//! false, so callers can chain them without checking every level.

using YyjsonDocPtr = std::unique_ptr<duckdb_yyjson::yyjson_doc, decltype(&duckdb_yyjson::yyjson_doc_free)>;

//! Parse a complete document. Returns nullptr and sets error for malformed or too deeply nested input.
YyjsonDocPtr ReadYyjsonDocument(const std::string &input, std::string &error,
                                duckdb_yyjson::yyjson_read_flag flags = duckdb_yyjson::YYJSON_READ_NOFLAG);
std::string YyjsonString(duckdb_yyjson::yyjson_val *value);
duckdb_yyjson::yyjson_val *YyjsonObjectGet(duckdb_yyjson::yyjson_val *object, const char *key);
duckdb_yyjson::yyjson_val *YyjsonArrayGet(duckdb_yyjson::yyjson_val *array, idx_t index);

//! Read a typed field of this object, leaving result unchanged when it is missing or has another type.
bool YyjsonDirectString(duckdb_yyjson::yyjson_val *object, const char *key, std::string &result);
bool YyjsonDirectInteger(duckdb_yyjson::yyjson_val *object, const char *key, int64_t &result);
bool YyjsonDirectDouble(duckdb_yyjson::yyjson_val *object, const char *key, double &result);
bool YyjsonDirectNumberArray(duckdb_yyjson::yyjson_val *object, const char *key, std::vector<double> &result);
//! The integer field, or -1 when the provider did not report it.
int64_t YyjsonIntegerOrMissing(duckdb_yyjson::yyjson_val *object, const char *key);
//! Read only JSON integers representable as int64_t, leaving result unchanged on failure.
bool YyjsonInteger(duckdb_yyjson::yyjson_val *value, int64_t &result);
bool YyjsonNumericArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result);

//! Search the whole document for the first field with this name, for envelopes that vary by gateway.
bool FindYyjsonStringField(duckdb_yyjson::yyjson_val *value, const std::string &field, std::string &result);
bool FindYyjsonNumberArrayField(duckdb_yyjson::yyjson_val *value, const std::string &field,
                                std::vector<double> &result);
bool FindFirstYyjsonNumberArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result);
//! The first matching integer field, or -1.
int64_t FindYyjsonIntegerValue(duckdb_yyjson::yyjson_val *root, const std::string &key);

} // namespace duckdb_ai
} // namespace duckdb
