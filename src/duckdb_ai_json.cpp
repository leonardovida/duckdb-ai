#include "duckdb_ai_yyjson.hpp"
#include "duckdb_ai_evals.hpp"
#include "duckdb_ai_json.hpp"
#include "duckdb_ai_provider.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/double_cast_operator.hpp"
#include "duckdb/common/stack_checker.hpp"
#include "duckdb/common/string_util.hpp"
#include "re2/re2.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>

namespace duckdb {
namespace duckdb_ai {

//===--------------------------------------------------------------------===//
// Reading provider JSON
//===--------------------------------------------------------------------===//

namespace {

//! Code that walks parsed JSON (conversion, lookups, schema validation) recurses once per nesting level, so a deeply
//! nested reply, which a looping model can produce, would overflow the stack. Such documents are rejected unparsed.
constexpr idx_t MAX_JSON_NESTING_DEPTH = 512;

std::string YyjsonParseError(const duckdb_yyjson::yyjson_read_err &read_error) {
	if (read_error.code == duckdb_yyjson::YYJSON_READ_SUCCESS) {
		return "";
	}
	return "malformed JSON at byte " + std::to_string(read_error.pos) + ": " + read_error.msg;
}

bool FindYyjsonIntegerField(duckdb_yyjson::yyjson_val *value, const std::string &field, int64_t &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (YyjsonString(key) == field && duckdb_yyjson::yyjson_is_int(child)) {
				// A matching unsigned overflow stops this object's search, just like a match.
				return YyjsonInteger(child, result);
			}
			if (FindYyjsonIntegerField(child, field, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindYyjsonIntegerField(child, field, result)) {
				return true;
			}
		}
	}
	return false;
}

} // namespace

bool JsonNestingWithinLimit(const std::string &input) {
	idx_t depth = 0;
	bool in_string = false;
	bool escaped = false;
	for (auto c : input) {
		if (in_string) {
			if (escaped) {
				escaped = false;
			} else if (c == '\\') {
				escaped = true;
			} else if (c == '"') {
				in_string = false;
			}
			continue;
		}
		if (c == '"') {
			in_string = true;
		} else if (c == '[' || c == '{') {
			if (++depth > MAX_JSON_NESTING_DEPTH) {
				return false;
			}
		} else if ((c == ']' || c == '}') && depth > 0) {
			depth--;
		}
	}
	return true;
}

YyjsonDocPtr ReadYyjsonDocument(const std::string &input, std::string &error, duckdb_yyjson::yyjson_read_flag flags) {
	if (!JsonNestingWithinLimit(input)) {
		error = "JSON is nested more than " + std::to_string(MAX_JSON_NESTING_DEPTH) + " levels deep";
		return YyjsonDocPtr(nullptr, duckdb_yyjson::yyjson_doc_free);
	}
	duckdb_yyjson::yyjson_read_err read_error;
	// No in-situ parsing: yyjson copies this input before processing it.
	auto mutable_input = const_cast<char *>(input.data()); // NOLINT(cppcoreguidelines-pro-type-const-cast)
	auto doc = duckdb_yyjson::yyjson_read_opts(mutable_input, input.size(), flags, nullptr, &read_error);
	if (!doc) {
		error = YyjsonParseError(read_error);
		return YyjsonDocPtr(nullptr, duckdb_yyjson::yyjson_doc_free);
	}
	return YyjsonDocPtr(doc, duckdb_yyjson::yyjson_doc_free);
}

std::string YyjsonString(duckdb_yyjson::yyjson_val *value) {
	return std::string(duckdb_yyjson::yyjson_get_str(value), duckdb_yyjson::yyjson_get_len(value));
}

duckdb_yyjson::yyjson_val *YyjsonObjectGet(duckdb_yyjson::yyjson_val *object, const char *key) {
	if (!object || !duckdb_yyjson::yyjson_is_obj(object)) {
		return nullptr;
	}
	return duckdb_yyjson::yyjson_obj_get(object, key);
}

duckdb_yyjson::yyjson_val *YyjsonArrayGet(duckdb_yyjson::yyjson_val *array, idx_t index) {
	if (!array || !duckdb_yyjson::yyjson_is_arr(array)) {
		return nullptr;
	}
	return duckdb_yyjson::yyjson_arr_get(array, static_cast<size_t>(index));
}

bool YyjsonDirectString(duckdb_yyjson::yyjson_val *object, const char *key, std::string &result) {
	auto value = YyjsonObjectGet(object, key);
	if (!value || !duckdb_yyjson::yyjson_is_str(value)) {
		return false;
	}
	result = YyjsonString(value);
	return true;
}

bool YyjsonDirectInteger(duckdb_yyjson::yyjson_val *object, const char *key, int64_t &result) {
	return YyjsonInteger(YyjsonObjectGet(object, key), result);
}

bool YyjsonDirectDouble(duckdb_yyjson::yyjson_val *object, const char *key, double &result) {
	auto value = YyjsonObjectGet(object, key);
	if (!value || !duckdb_yyjson::yyjson_is_num(value)) {
		return false;
	}
	result = duckdb_yyjson::yyjson_get_num(value);
	return true;
}

bool YyjsonDirectNumberArray(duckdb_yyjson::yyjson_val *object, const char *key, std::vector<double> &result) {
	auto value = YyjsonObjectGet(object, key);
	return value && YyjsonNumericArray(value, result);
}

int64_t YyjsonIntegerOrMissing(duckdb_yyjson::yyjson_val *object, const char *key) {
	int64_t result = -1;
	YyjsonDirectInteger(object, key, result);
	return result;
}

bool YyjsonInteger(duckdb_yyjson::yyjson_val *value, int64_t &result) {
	if (!value || !duckdb_yyjson::yyjson_is_int(value)) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_uint(value)) {
		auto unsigned_value = duckdb_yyjson::yyjson_get_uint(value);
		if (unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
			return false;
		}
		result = static_cast<int64_t>(unsigned_value);
	} else {
		result = duckdb_yyjson::yyjson_get_sint(value);
	}
	return true;
}

bool YyjsonNumericArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result) {
	if (!duckdb_yyjson::yyjson_is_arr(value)) {
		return false;
	}
	duckdb_yyjson::yyjson_val *child;
	size_t index;
	size_t max;
	yyjson_arr_foreach(value, index, max, child) {
		if (!duckdb_yyjson::yyjson_is_num(child)) {
			return false;
		}
		result.push_back(duckdb_yyjson::yyjson_get_num(child));
	}
	return true;
}

bool FindYyjsonStringField(duckdb_yyjson::yyjson_val *value, const std::string &field, std::string &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (YyjsonString(key) == field && duckdb_yyjson::yyjson_is_str(child)) {
				result = YyjsonString(child);
				return true;
			}
			if (FindYyjsonStringField(child, field, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindYyjsonStringField(child, field, result)) {
				return true;
			}
		}
	}
	return false;
}

bool FindYyjsonNumberArrayField(duckdb_yyjson::yyjson_val *value, const std::string &field,
                                std::vector<double> &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (YyjsonString(key) == field && FindFirstYyjsonNumberArray(child, result)) {
				return true;
			}
			if (FindYyjsonNumberArrayField(child, field, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindYyjsonNumberArrayField(child, field, result)) {
				return true;
			}
		}
	}
	return false;
}

bool FindFirstYyjsonNumberArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		std::vector<double> candidate;
		if (YyjsonNumericArray(value, candidate)) {
			result = std::move(candidate);
			return true;
		}
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindFirstYyjsonNumberArray(child, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (FindFirstYyjsonNumberArray(child, result)) {
				return true;
			}
		}
	}
	return false;
}

int64_t FindYyjsonIntegerValue(duckdb_yyjson::yyjson_val *root, const std::string &key) {
	int64_t value = -1;
	if (FindYyjsonIntegerField(root, key, value)) {
		return value;
	}
	return -1;
}

//===--------------------------------------------------------------------===//
// JSON values and JSON Schema validation
//===--------------------------------------------------------------------===//

namespace {

enum class JsonValueType { NULL_VALUE, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

struct JsonValue {
	JsonValueType type = JsonValueType::NULL_VALUE;
	bool boolean_value = false;
	double number_value = 0;
	bool number_is_integer = false;
	//! Preserve the JSON numeric lexeme for exact decimal comparisons and projection.
	std::string number_text;
	std::string string_value;
	std::vector<JsonValue> array_value;
	std::map<std::string, JsonValue> object_value;
	//! Object keys in document order, so schema properties keep the order the user wrote.
	std::vector<std::string> object_keys;
};

int CompareIntegerText(const std::string &left, const std::string &right) {
	auto left_negative = left[0] == '-';
	auto right_negative = right[0] == '-';
	if (left_negative != right_negative) {
		return left_negative ? -1 : 1;
	}
	auto result = left.size() == right.size() ? left.compare(right) : (left.size() < right.size() ? -1 : 1);
	return left_negative ? -result : result;
}

std::string UnsignedDecimalAdd(const std::string &left, const std::string &right) {
	std::string result(std::max(left.size(), right.size()) + 1, '0');
	idx_t l = left.size(), r = right.size(), output = result.size();
	int carry = 0;
	while (l > 0 || r > 0 || carry > 0) {
		auto digit = carry + (l > 0 ? left[--l] - '0' : 0) + (r > 0 ? right[--r] - '0' : 0);
		result[--output] = static_cast<char>('0' + digit % 10);
		carry = digit / 10;
	}
	auto first = result.find_first_not_of('0');
	return first == std::string::npos ? "0" : result.substr(first);
}

// left >= right, with both magnitudes normalized and nonnegative.
std::string UnsignedDecimalSubtract(const std::string &left, const std::string &right) {
	auto result = left;
	idx_t l = left.size(), r = right.size();
	int borrow = 0;
	while (l > 0) {
		auto digit = left[--l] - '0' - borrow - (r > 0 ? right[--r] - '0' : 0);
		borrow = digit < 0 ? 1 : 0;
		result[l] = static_cast<char>('0' + digit + borrow * 10);
	}
	auto first = result.find_first_not_of('0');
	return first == std::string::npos ? "0" : result.substr(first);
}

std::string AddDecimalExponent(std::string exponent, int64_t adjustment) {
	auto negative = !exponent.empty() && exponent[0] == '-';
	auto first = exponent.find_first_not_of("+-0");
	auto magnitude = first == std::string::npos ? std::string("0") : exponent.substr(first);
	if (magnitude == "0") {
		negative = false;
	}
	// adjustment is bounded by the input length, not by the exponent lexeme.
	auto adjustment_negative = adjustment < 0;
	auto other = std::to_string(adjustment_negative ? -adjustment : adjustment);
	if (negative == adjustment_negative) {
		magnitude = UnsignedDecimalAdd(magnitude, other);
	} else if (CompareIntegerText(magnitude, other) >= 0) {
		magnitude = UnsignedDecimalSubtract(magnitude, other);
	} else {
		magnitude = UnsignedDecimalSubtract(other, magnitude);
		negative = adjustment_negative;
	}
	return negative && magnitude != "0" ? "-" + magnitude : magnitude;
}

struct ExactDecimalNumber {
	bool negative;
	std::string digits;
	//! Position of the decimal point relative to the first significant digit.
	std::string order;
};

ExactDecimalNumber ExactDecimal(const JsonValue &value) {
	auto text = value.number_text.empty() ? JsonDoubleExact(value.number_value) : value.number_text;
	ExactDecimalNumber result {text[0] == '-', "", "0"};
	auto exponent_start = text.find_first_of("eE");
	auto coefficient_end = exponent_start == std::string::npos ? text.size() : exponent_start;
	auto point = text.find('.');
	auto fraction_digits = point == std::string::npos ? 0 : coefficient_end - point - 1;
	for (idx_t i = result.negative ? 1 : 0; i < coefficient_end; i++) {
		if (text[i] != '.') {
			result.digits += text[i];
		}
	}
	auto first = result.digits.find_first_not_of('0');
	if (first == std::string::npos) {
		return {false, "0", "0"};
	}
	result.digits.erase(0, first);
	auto exponent = exponent_start == std::string::npos ? std::string("0") : text.substr(exponent_start + 1);
	result.order = AddDecimalExponent(exponent, NumericCast<int64_t>(result.digits.size()) -
	                                                NumericCast<int64_t>(fraction_digits));
	result.digits.erase(result.digits.find_last_not_of('0') + 1);
	return result;
}

std::string ExactIntegerText(const JsonValue &value) {
	auto number = ExactDecimal(value);
	if (number.digits == "0") {
		return "0";
	}
	if (CompareIntegerText(number.order, std::to_string(number.digits.size())) < 0) {
		return "";
	}
	// Nonzero numbers accepted by the parser are finite doubles, so integral
	// values have at most 309 decimal digits. Check before narrowing the exponent.
	if (CompareIntegerText(number.order, "309") > 0) {
		throw InvalidInputException("JSON integer is outside the finite DOUBLE range");
	}
	auto length = static_cast<size_t>(std::stoull(number.order));
	return (number.negative ? "-" : "") + number.digits + std::string(length - number.digits.size(), '0');
}

bool IsExactIntegerMultiple(std::string magnitude, const std::string &divisor) {
	if (magnitude[0] == '-') {
		magnitude.erase(0, 1);
	}
	std::string remainder = "0";
	for (auto digit : magnitude) {
		remainder = remainder == "0" ? std::string(1, digit) : remainder + digit;
		while (CompareIntegerText(remainder, divisor) >= 0) {
			remainder = UnsignedDecimalSubtract(remainder, divisor);
		}
	}
	return remainder == "0";
}

//! Decimal divisibility, so 123456.78 is a multiple of 0.01 although neither has an exact double.
bool IsExactMultiple(const JsonValue &value, const JsonValue &divisor) {
	auto dividend = ExactDecimal(value);
	auto unit = ExactDecimal(divisor);
	if (dividend.digits == "0") {
		return true;
	}
	// Both numbers are digits * 10^(order - digits.size()). Digits never end in zero, so a dividend with more decimal
	// places than the divisor cannot be a multiple.
	auto dividend_exponent = AddDecimalExponent(dividend.order, -NumericCast<int64_t>(dividend.digits.size()));
	auto unit_exponent = AddDecimalExponent(unit.order, -NumericCast<int64_t>(unit.digits.size()));
	if (CompareIntegerText(dividend_exponent, unit_exponent) < 0) {
		return false;
	}
	// The divisor is a nonzero double, so its exponent is small. A dividend is at most 1e309.
	auto zeros = std::stoll(dividend_exponent) - std::stoll(unit_exponent);
	return IsExactIntegerMultiple(dividend.digits + std::string(NumericCast<size_t>(zeros), '0'), unit.digits);
}

bool ConvertYyjsonValue(duckdb_yyjson::yyjson_val *source, JsonValue &target, std::string &error,
                        bool strict_keys = false) {
	if (!source || duckdb_yyjson::yyjson_is_null(source)) {
		target.type = JsonValueType::NULL_VALUE;
		return true;
	}
	if (duckdb_yyjson::yyjson_is_bool(source)) {
		target.type = JsonValueType::BOOLEAN;
		target.boolean_value = duckdb_yyjson::yyjson_get_bool(source);
		return true;
	}
	if (duckdb_yyjson::yyjson_is_raw(source)) {
		target.type = JsonValueType::NUMBER;
		auto text = std::string(duckdb_yyjson::yyjson_get_raw(source), duckdb_yyjson::yyjson_get_len(source));
		// strtod follows the process LC_NUMERIC locale and would stop at the '.' under a comma-decimal locale.
		if (!TryDoubleCast<double>(text.c_str(), text.size(), target.number_value, false)) {
			error = "invalid JSON number";
			return false;
		}
		if (!std::isfinite(target.number_value)) {
			error = "JSON number is outside the finite DOUBLE range";
			return false;
		}
		target.number_text = std::move(text);
		target.number_is_integer = !ExactIntegerText(target).empty();
		return true;
	}
	if (duckdb_yyjson::yyjson_is_num(source)) {
		target.type = JsonValueType::NUMBER;
		target.number_value = duckdb_yyjson::yyjson_get_num(source);
		target.number_is_integer = duckdb_yyjson::yyjson_is_int(source);
		if (target.number_is_integer) {
			target.number_text = duckdb_yyjson::yyjson_is_uint(source)
			                         ? std::to_string(duckdb_yyjson::yyjson_get_uint(source))
			                         : std::to_string(duckdb_yyjson::yyjson_get_sint(source));
		}
		return true;
	}
	if (duckdb_yyjson::yyjson_is_str(source)) {
		target.type = JsonValueType::STRING;
		target.string_value = YyjsonString(source);
		return true;
	}
	if (duckdb_yyjson::yyjson_is_arr(source)) {
		target.type = JsonValueType::ARRAY;
		duckdb_yyjson::yyjson_val *entry;
		size_t index;
		size_t max;
		yyjson_arr_foreach(source, index, max, entry) {
			JsonValue child;
			if (!ConvertYyjsonValue(entry, child, error, strict_keys)) {
				return false;
			}
			target.array_value.push_back(std::move(child));
		}
		return true;
	}
	if (duckdb_yyjson::yyjson_is_obj(source)) {
		target.type = JsonValueType::OBJECT;
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *value;
		size_t index;
		size_t max;
		yyjson_obj_foreach(source, index, max, key, value) {
			JsonValue child;
			if (!ConvertYyjsonValue(value, child, error, strict_keys)) {
				return false;
			}
			auto name = YyjsonString(key);
			if (target.object_value.find(name) == target.object_value.end()) {
				target.object_keys.push_back(name);
			} else if (strict_keys) {
				error = "Duplicate object key";
				return false;
			}
			target.object_value[name] = std::move(child);
		}
		return true;
	}
	error = "unsupported JSON value type";
	return false;
}

bool ParseJsonValueDocument(const std::string &input, JsonValue &value, std::string &error, bool strict_keys = false) {
	auto doc = ReadYyjsonDocument(input, error, duckdb_yyjson::YYJSON_READ_NUMBER_AS_RAW);
	if (!doc) {
		return false;
	}
	auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
	if (!root) {
		error = "empty JSON document";
		return false;
	}
	return ConvertYyjsonValue(root, value, error, strict_keys);
}

const JsonValue *ObjectField(const JsonValue &value, const std::string &field) {
	if (value.type != JsonValueType::OBJECT) {
		return nullptr;
	}
	auto entry = value.object_value.find(field);
	return entry == value.object_value.end() ? nullptr : &entry->second;
}

bool SchemaNumberField(const JsonValue &schema, const std::string &field, double &value) {
	auto field_value = ObjectField(schema, field);
	if (!field_value || field_value->type != JsonValueType::NUMBER) {
		return false;
	}
	value = field_value->number_value;
	return true;
}

bool SchemaNonNegativeIntegerField(const JsonValue &schema, const std::string &field, int64_t &value) {
	auto field_value = ObjectField(schema, field);
	if (!field_value || field_value->type != JsonValueType::NUMBER) {
		return false;
	}
	auto integer = ExactIntegerText(*field_value);
	if (integer.empty() || integer[0] == '-' ||
	    CompareIntegerText(integer, std::to_string(std::numeric_limits<int64_t>::max())) > 0) {
		return false;
	}
	value = std::stoll(integer);
	return true;
}

bool IsJsonInteger(const JsonValue &value) {
	if (value.type != JsonValueType::NUMBER) {
		return false;
	}
	return value.number_is_integer || !ExactIntegerText(value).empty();
}

std::string JsonTypeName(const JsonValue &value) {
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		return "null";
	case JsonValueType::BOOLEAN:
		return "boolean";
	case JsonValueType::NUMBER:
		return IsJsonInteger(value) ? "integer" : "number";
	case JsonValueType::STRING:
		return "string";
	case JsonValueType::ARRAY:
		return "array";
	case JsonValueType::OBJECT:
		return "object";
	}
	return "unknown";
}

int CompareJsonNumbers(const JsonValue &left, const JsonValue &right) {
	auto l = ExactDecimal(left);
	auto r = ExactDecimal(right);
	if (l.digits == "0" || r.digits == "0") {
		if (l.digits == r.digits) {
			return 0;
		}
		return l.digits == "0" ? (r.negative ? 1 : -1) : (l.negative ? -1 : 1);
	}
	if (l.negative != r.negative) {
		return l.negative ? -1 : 1;
	}
	auto comparison = CompareIntegerText(l.order, r.order);
	if (comparison == 0) {
		for (idx_t i = 0; i < std::max(l.digits.size(), r.digits.size()); i++) {
			auto a = i < l.digits.size() ? l.digits[i] : '0';
			auto b = i < r.digits.size() ? r.digits[i] : '0';
			if (a != b) {
				comparison = a < b ? -1 : 1;
				break;
			}
		}
	}
	return l.negative ? -comparison : comparison;
}

bool JsonValueEquals(const JsonValue &left, const JsonValue &right) {
	if (left.type == JsonValueType::NUMBER && right.type == JsonValueType::NUMBER) {
		return CompareJsonNumbers(left, right) == 0;
	}
	if (left.type != right.type) {
		return false;
	}
	switch (left.type) {
	case JsonValueType::NULL_VALUE:
		return true;
	case JsonValueType::BOOLEAN:
		return left.boolean_value == right.boolean_value;
	case JsonValueType::STRING:
		return left.string_value == right.string_value;
	case JsonValueType::ARRAY:
		if (left.array_value.size() != right.array_value.size()) {
			return false;
		}
		for (idx_t i = 0; i < left.array_value.size(); i++) {
			if (!JsonValueEquals(left.array_value[i], right.array_value[i])) {
				return false;
			}
		}
		return true;
	case JsonValueType::OBJECT:
		if (left.object_value.size() != right.object_value.size()) {
			return false;
		}
		for (auto &entry : left.object_value) {
			auto right_entry = right.object_value.find(entry.first);
			if (right_entry == right.object_value.end() || !JsonValueEquals(entry.second, right_entry->second)) {
				return false;
			}
		}
		return true;
	case JsonValueType::NUMBER:
		break;
	}
	return false;
}

void HashCombine(size_t &seed, size_t value) {
	seed ^= value + 0x9e3779b9 + (seed << 6U) + (seed >> 2U);
}

size_t JsonValueHash(const JsonValue &value) {
	auto hash = std::hash<int> {}(static_cast<int>(value.type));
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		return hash;
	case JsonValueType::BOOLEAN:
		HashCombine(hash, std::hash<bool> {}(value.boolean_value));
		return hash;
	case JsonValueType::NUMBER:
		// Equivalent decimal spellings, including signed zero, share a hash.
		{
			auto number = ExactDecimal(value);
			HashCombine(hash, std::hash<bool> {}(number.negative));
			HashCombine(hash, std::hash<std::string> {}(number.digits));
			HashCombine(hash, std::hash<std::string> {}(number.order));
		}
		return hash;
	case JsonValueType::STRING:
		HashCombine(hash, std::hash<std::string> {}(value.string_value));
		return hash;
	case JsonValueType::ARRAY:
		for (auto &entry : value.array_value) {
			HashCombine(hash, JsonValueHash(entry));
		}
		return hash;
	case JsonValueType::OBJECT:
		for (auto &entry : value.object_value) {
			HashCombine(hash, std::hash<std::string> {}(entry.first));
			HashCombine(hash, JsonValueHash(entry.second));
		}
		return hash;
	}
	return hash;
}

std::string JsonValueToJson(const JsonValue &value) {
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		return "null";
	case JsonValueType::BOOLEAN:
		return value.boolean_value ? "true" : "false";
	case JsonValueType::NUMBER:
		return value.number_text.empty() ? JsonDoubleExact(value.number_value) : value.number_text;
	case JsonValueType::STRING:
		return "\"" + JsonEscape(value.string_value) + "\"";
	case JsonValueType::ARRAY: {
		std::string output = "[";
		for (idx_t i = 0; i < value.array_value.size(); i++) {
			if (i > 0) {
				output += ',';
			}
			output += JsonValueToJson(value.array_value[i]);
		}
		output += ']';
		return output;
	}
	case JsonValueType::OBJECT: {
		std::string output = "{";
		bool first = true;
		for (auto &entry : value.object_value) {
			if (!first) {
				output += ',';
			}
			first = false;
			output += "\"" + JsonEscape(entry.first) + "\":" + JsonValueToJson(entry.second);
		}
		output += '}';
		return output;
	}
	}
	return "null";
}

bool SchemaTypeAllows(const JsonValue &type_schema, const JsonValue &value) {
	auto value_type = JsonTypeName(value);
	auto allows_type = [&](const std::string &type_name) {
		return type_name == value_type || (type_name == "number" && value.type == JsonValueType::NUMBER) ||
		       (type_name == "integer" && IsJsonInteger(value));
	};
	if (type_schema.type == JsonValueType::STRING) {
		return allows_type(type_schema.string_value);
	}
	if (type_schema.type == JsonValueType::ARRAY) {
		for (auto &entry : type_schema.array_value) {
			if (entry.type == JsonValueType::STRING && allows_type(entry.string_value)) {
				return true;
			}
		}
		return false;
	}
	return true;
}

std::string JsonPathChild(const std::string &path, const std::string &field) {
	return path + "." + field;
}

std::string JsonPathIndex(const std::string &path, idx_t index) {
	return path + "[" + std::to_string(index) + "]";
}

std::string SchemaTypeName(const JsonValue &schema) {
	auto type_schema = ObjectField(schema, "type");
	if (type_schema && type_schema->type == JsonValueType::STRING) {
		return type_schema->string_value;
	}
	if (type_schema && type_schema->type == JsonValueType::ARRAY) {
		std::set<std::string> types;
		for (auto &entry : type_schema->array_value) {
			if (entry.type == JsonValueType::STRING && entry.string_value != "null") {
				types.insert(entry.string_value);
			}
		}
		if (types.size() == 1) {
			return *types.begin();
		}
		if (types == std::set<std::string> {"integer", "number"}) {
			return "number";
		}
		// Mixed types such as ["string", "integer"] have no single column type, so keep the JSON text.
		return types.empty() ? "null" : "json";
	}
	if (ObjectField(schema, "properties")) {
		return "object";
	}
	if (ObjectField(schema, "items")) {
		return "array";
	}
	return "json";
}

// Resolve the local JSON Pointer subset shared by record binding and response validation.
const JsonValue *ResolveLocalSchemaReference(const JsonValue &root, const std::string &reference,
                                             bool allow_array_elements) {
	if (reference.empty() || reference[0] != '#') {
		return nullptr;
	}
	// The fragment of a URI is percent-encoded: "#/$defs/Postal%20Address".
	auto pointer = StringUtil::URLDecode(reference.substr(1));
	const JsonValue *node = &root;
	size_t position = 0;
	while (node && position < pointer.size()) {
		if (pointer[position] != '/') {
			return nullptr;
		}
		auto next = pointer.find('/', position + 1);
		auto token = pointer.substr(position + 1, next == std::string::npos ? std::string::npos : next - position - 1);
		std::string unescaped;
		for (size_t i = 0; i < token.size(); i++) {
			if (token[i] == '~') {
				if (i + 1 >= token.size() || (token[i + 1] != '0' && token[i + 1] != '1')) {
					return nullptr;
				}
				unescaped += token[++i] == '0' ? '~' : '/';
			} else {
				unescaped += token[i];
			}
		}
		if (node->type == JsonValueType::ARRAY && allow_array_elements) {
			if (unescaped.empty() || (unescaped.size() > 1 && unescaped[0] == '0')) {
				return nullptr;
			}
			idx_t index = 0;
			for (auto digit : unescaped) {
				if (digit < '0' || digit > '9' || index >= node->array_value.size()) {
					return nullptr;
				}
				index = index * 10 + static_cast<idx_t>(digit - '0');
			}
			node = index < node->array_value.size() ? &node->array_value[index] : nullptr;
		} else {
			node = ObjectField(*node, unescaped);
		}
		position = next == std::string::npos ? pointer.size() : next;
	}
	return node;
}

//! Follows a local "$ref" (for example "#/$defs/Address") and unwraps an anyOf or oneOf with one non-null branch,
//! so {"anyOf": [{"type": "string"}, {"type": "null"}]} maps like {"type": "string"}.
const JsonValue *ResolveSchemaNode(const JsonValue &root, const JsonValue *schema, idx_t depth = 0) {
	if (depth > 32 || schema->type != JsonValueType::OBJECT) {
		return schema;
	}
	auto ref = ObjectField(*schema, "$ref");
	if (ref && ref->type == JsonValueType::STRING && !ref->string_value.empty() && ref->string_value[0] == '#') {
		// Preserve the existing object-only reference lookup used to choose SQL column types.
		auto node = ResolveLocalSchemaReference(root, ref->string_value, false);
		return node ? ResolveSchemaNode(root, node, depth + 1) : schema;
	}
	if (ObjectField(*schema, "type") || ObjectField(*schema, "properties")) {
		return schema;
	}
	for (auto keyword : {"anyOf", "oneOf"}) {
		auto branches = ObjectField(*schema, keyword);
		if (!branches || branches->type != JsonValueType::ARRAY) {
			continue;
		}
		const JsonValue *only = nullptr;
		idx_t non_null = 0;
		for (auto &branch : branches->array_value) {
			auto resolved = ResolveSchemaNode(root, &branch, depth + 1);
			if (SchemaTypeName(*resolved) != "null") {
				only = resolved;
				non_null++;
			}
		}
		if (non_null == 1) {
			return only;
		}
	}
	return schema;
}

//! Bounds the expansion of a response schema into SQL columns.
struct SchemaExpansion {
	//! Object schemas currently being expanded; a "$ref" back to one of them is a recursive schema.
	std::vector<const JsonValue *> active;
	idx_t properties = 0;
	bool too_large = false;
};

constexpr idx_t MAX_SCHEMA_COLUMN_PROPERTIES = 10000;
//! As many levels as a schema without references can have.
constexpr idx_t MAX_SCHEMA_COLUMN_LEVELS = MAX_JSON_NESTING_DEPTH / 2;

void ExtractSchemaPropertyList(const JsonValue &root, const JsonValue &schema_p,
                               std::vector<JsonSchemaProperty> &properties, SchemaExpansion &expansion) {
	auto &schema = *ResolveSchemaNode(root, &schema_p);
	if (schema.type != JsonValueType::OBJECT) {
		return;
	}
	auto properties_schema = ObjectField(schema, "properties");
	if (!properties_schema || properties_schema->type != JsonValueType::OBJECT) {
		return;
	}
	// A recursive schema has no finite column type. Leave the property without children so it maps to JSON text;
	// response validation still follows the reference. DuckDB walks a type recursively, so its levels are limited too.
	if (expansion.active.size() >= MAX_SCHEMA_COLUMN_LEVELS ||
	    std::find(expansion.active.begin(), expansion.active.end(), &schema) != expansion.active.end()) {
		return;
	}
	expansion.active.push_back(&schema);
	auto required_schema = ObjectField(schema, "required");
	for (auto &name : properties_schema->object_keys) {
		// Shared references are expanded once per use, so nested sharing grows exponentially.
		if (expansion.too_large || ++expansion.properties > MAX_SCHEMA_COLUMN_PROPERTIES) {
			expansion.too_large = true;
			break;
		}
		auto &property_schema = *ResolveSchemaNode(root, &properties_schema->object_value.at(name));
		JsonSchemaProperty property;
		property.name = name;
		property.type = property_schema.type == JsonValueType::OBJECT ? SchemaTypeName(property_schema) : "json";
		property.required = false;
		if (required_schema && required_schema->type == JsonValueType::ARRAY) {
			for (auto &required : required_schema->array_value) {
				if (required.type == JsonValueType::STRING && required.string_value == property.name) {
					property.required = true;
					break;
				}
			}
		}
		if (property.type == "object" && property_schema.type == JsonValueType::OBJECT) {
			ExtractSchemaPropertyList(root, property_schema, property.children, expansion);
		}
		if (property.type == "array" && property_schema.type == JsonValueType::OBJECT) {
			auto items_schema = ObjectField(property_schema, "items");
			// The elements of a tuple can have different types, so it has no typed list.
			if (items_schema && items_schema->type == JsonValueType::OBJECT &&
			    !ObjectField(property_schema, "prefixItems")) {
				auto &item_schema = *ResolveSchemaNode(root, items_schema);
				property.item_type = SchemaTypeName(item_schema);
				if (property.item_type == "object") {
					ExtractSchemaPropertyList(root, item_schema, property.item_children, expansion);
				}
			}
		}
		properties.push_back(std::move(property));
	}
	expansion.active.pop_back();
}

struct SchemaValidationContext {
	const JsonValue &root;
	std::vector<std::pair<const JsonValue *, const JsonValue *>> references;
	//! A problem of the schema itself. It is reported even when "not" or "anyOf" would turn it into a match.
	std::string schema_error;
	//! How many schemas are being checked inside each other.
	idx_t stack_depth;
};

//! The threads of macOS have a stack of 512 KB, and each schema inside another takes up to 832 bytes of it. A reference
//! at each level of a nested reply can lead through several of them, such as "anyOf" and "allOf".
constexpr idx_t MAX_SCHEMA_STACK_DEPTH = 512;

//! Returns false for an invalid pattern too, and then sets the schema error.
bool RegexMatches(const std::string &value, const std::string &pattern, const std::string &path,
                  SchemaValidationContext &context) {
	static std::mutex regex_cache_mutex;
	static std::unordered_map<std::string, std::shared_ptr<duckdb_re2::RE2>> regex_cache;
	constexpr size_t max_regex_cache_entries = 256;
	try {
		std::shared_ptr<duckdb_re2::RE2> regex;
		{
			std::lock_guard<std::mutex> lock(regex_cache_mutex);
			auto entry = regex_cache.find(pattern);
			if (entry == regex_cache.end()) {
				if (regex_cache.size() >= max_regex_cache_entries) {
					regex_cache.clear();
				}
				regex = std::make_shared<duckdb_re2::RE2>(pattern);
				if (!regex->ok()) {
					context.schema_error = path + " schema pattern is invalid: " + regex->error();
					return false;
				}
				regex_cache.emplace(pattern, regex);
			} else {
				regex = entry->second;
			}
		}
		return duckdb_re2::RE2::PartialMatch(duckdb_re2::StringPiece(value.data(), value.size()), *regex);
	} catch (std::exception &ex) {
		context.schema_error = path + " schema pattern is invalid: " + ex.what();
		return false;
	}
}

bool ValidateJsonValueAgainstSchema(const JsonValue &value, const JsonValue &schema, const std::string &path,
                                    std::string &error, SchemaValidationContext &context) {
	if (schema.type == JsonValueType::BOOLEAN) {
		if (!schema.boolean_value) {
			error = path + " is not allowed by false schema";
		}
		return schema.boolean_value;
	}
	if (schema.type != JsonValueType::OBJECT) {
		return true;
	}
	StackChecker<SchemaValidationContext> level(context, 1);
	if (context.stack_depth > MAX_SCHEMA_STACK_DEPTH) {
		context.schema_error = path + " has an excessively nested schema";
		error = context.schema_error;
		return false;
	}
	auto ref = ObjectField(schema, "$ref");
	if (ref) {
		auto target = ref->type == JsonValueType::STRING
		                  ? ResolveLocalSchemaReference(context.root, ref->string_value, true)
		                  : nullptr;
		if (!target || (target->type != JsonValueType::OBJECT && target->type != JsonValueType::BOOLEAN)) {
			context.schema_error = path + " has an unresolved or unsupported schema $ref";
			error = context.schema_error;
			return false;
		}
		auto edge = std::make_pair(&value, &schema);
		if (context.references.size() >= 128 ||
		    std::find(context.references.begin(), context.references.end(), edge) != context.references.end()) {
			context.schema_error = path + " has a cyclic or excessively nested schema $ref";
			error = context.schema_error;
			return false;
		}
		context.references.push_back(edge);
		auto valid = ValidateJsonValueAgainstSchema(value, *target, path, error, context);
		context.references.pop_back();
		if (!valid) {
			return false;
		}
		// A reference and its sibling constraints must both hold.
	}
	auto all_of_schema = ObjectField(schema, "allOf");
	if (all_of_schema && all_of_schema->type == JsonValueType::ARRAY) {
		for (idx_t i = 0; i < all_of_schema->array_value.size(); i++) {
			std::string child_error;
			if (!ValidateJsonValueAgainstSchema(value, all_of_schema->array_value[i], path, child_error, context)) {
				error = path + " failed allOf schema " + std::to_string(i) + ": " + child_error;
				return false;
			}
		}
	}
	auto any_of_schema = ObjectField(schema, "anyOf");
	if (any_of_schema && any_of_schema->type == JsonValueType::ARRAY) {
		auto matched = false;
		for (auto &candidate : any_of_schema->array_value) {
			std::string child_error;
			if (ValidateJsonValueAgainstSchema(value, candidate, path, child_error, context)) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			error = path + " does not match any schema in anyOf";
			return false;
		}
	}
	auto one_of_schema = ObjectField(schema, "oneOf");
	if (one_of_schema && one_of_schema->type == JsonValueType::ARRAY) {
		idx_t matches = 0;
		for (auto &candidate : one_of_schema->array_value) {
			std::string child_error;
			if (ValidateJsonValueAgainstSchema(value, candidate, path, child_error, context)) {
				matches++;
			}
		}
		if (matches != 1) {
			error = path + " matched " + std::to_string(matches) + " schemas in oneOf";
			return false;
		}
	}
	auto not_schema = ObjectField(schema, "not");
	if (not_schema) {
		std::string child_error;
		if (ValidateJsonValueAgainstSchema(value, *not_schema, path, child_error, context)) {
			error = path + " matched schema in not";
			return false;
		}
	}
	auto if_schema = ObjectField(schema, "if");
	if (if_schema) {
		std::string child_error;
		auto condition = ValidateJsonValueAgainstSchema(value, *if_schema, path, child_error, context);
		auto keyword = condition ? "then" : "else";
		auto branch_schema = ObjectField(schema, keyword);
		if (branch_schema && !ValidateJsonValueAgainstSchema(value, *branch_schema, path, child_error, context)) {
			error = path + " failed the schema in " + keyword + ": " + child_error;
			return false;
		}
	}
	auto const_schema = ObjectField(schema, "const");
	if (const_schema && !JsonValueEquals(value, *const_schema)) {
		error = path + " does not match schema const";
		return false;
	}
	auto enum_schema = ObjectField(schema, "enum");
	if (enum_schema && enum_schema->type == JsonValueType::ARRAY) {
		auto matched = false;
		for (auto &allowed : enum_schema->array_value) {
			if (JsonValueEquals(value, allowed)) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			error = path + " does not match any schema enum value";
			return false;
		}
	}
	auto type_schema = ObjectField(schema, "type");
	if (type_schema && !SchemaTypeAllows(*type_schema, value)) {
		error = path + " expected " +
		        (type_schema->type == JsonValueType::STRING ? type_schema->string_value : "one of schema type values") +
		        " but got " + JsonTypeName(value);
		return false;
	}
	if (value.type == JsonValueType::NUMBER) {
		double numeric_bound;
		auto exclusive_minimum = ObjectField(schema, "exclusiveMinimum");
		if (exclusive_minimum && exclusive_minimum->type == JsonValueType::NUMBER &&
		    CompareJsonNumbers(value, *exclusive_minimum) <= 0) {
			error = path + " must be greater than " + JsonDouble(exclusive_minimum->number_value);
			return false;
		}
		if (exclusive_minimum && exclusive_minimum->type == JsonValueType::BOOLEAN &&
		    exclusive_minimum->boolean_value && SchemaNumberField(schema, "minimum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "minimum")) <= 0) {
			error = path + " must be greater than " + JsonDouble(numeric_bound);
			return false;
		}
		if (SchemaNumberField(schema, "minimum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "minimum")) < 0) {
			error = path + " must be greater than or equal to " + JsonDouble(numeric_bound);
			return false;
		}
		auto exclusive_maximum = ObjectField(schema, "exclusiveMaximum");
		if (exclusive_maximum && exclusive_maximum->type == JsonValueType::NUMBER &&
		    CompareJsonNumbers(value, *exclusive_maximum) >= 0) {
			error = path + " must be less than " + JsonDouble(exclusive_maximum->number_value);
			return false;
		}
		if (exclusive_maximum && exclusive_maximum->type == JsonValueType::BOOLEAN &&
		    exclusive_maximum->boolean_value && SchemaNumberField(schema, "maximum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "maximum")) >= 0) {
			error = path + " must be less than " + JsonDouble(numeric_bound);
			return false;
		}
		if (SchemaNumberField(schema, "maximum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "maximum")) > 0) {
			error = path + " must be less than or equal to " + JsonDouble(numeric_bound);
			return false;
		}
		if (SchemaNumberField(schema, "multipleOf", numeric_bound) && numeric_bound > 0) {
			auto &divisor = *ObjectField(schema, "multipleOf");
			if (!IsExactMultiple(value, divisor)) {
				error = path + " must be a multiple of " +
				        (IsJsonInteger(divisor) ? ExactIntegerText(divisor) : JsonDouble(numeric_bound));
				return false;
			}
		}
	}
	if (value.type == JsonValueType::STRING) {
		// JSON Schema lengths count Unicode code points, including combining marks.
		auto string_length = std::count_if(value.string_value.begin(), value.string_value.end(),
		                                   [](unsigned char c) { return (c & 0xc0U) != 0x80; });
		int64_t string_limit;
		if (SchemaNonNegativeIntegerField(schema, "minLength", string_limit) && string_length < string_limit) {
			error = path + " length must be at least " + std::to_string(string_limit);
			return false;
		}
		if (SchemaNonNegativeIntegerField(schema, "maxLength", string_limit) && string_length > string_limit) {
			error = path + " length must be at most " + std::to_string(string_limit);
			return false;
		}
		auto pattern_schema = ObjectField(schema, "pattern");
		if (pattern_schema && pattern_schema->type == JsonValueType::STRING) {
			if (!RegexMatches(value.string_value, pattern_schema->string_value, path, context)) {
				error = path + " does not match schema pattern";
				return false;
			}
		}
	}
	if (value.type == JsonValueType::OBJECT) {
		auto properties_schema = ObjectField(schema, "properties");
		auto pattern_properties_schema = ObjectField(schema, "patternProperties");
		auto additional_schema = ObjectField(schema, "additionalProperties");
		std::set<std::string> matched_pattern_properties;
		auto required_schema = ObjectField(schema, "required");
		int64_t property_limit;
		if (SchemaNonNegativeIntegerField(schema, "minProperties", property_limit) &&
		    value.object_value.size() < static_cast<idx_t>(property_limit)) {
			error = path + " must have at least " + std::to_string(property_limit) + " properties";
			return false;
		}
		if (SchemaNonNegativeIntegerField(schema, "maxProperties", property_limit) &&
		    value.object_value.size() > static_cast<idx_t>(property_limit)) {
			error = path + " must have at most " + std::to_string(property_limit) + " properties";
			return false;
		}
		if (required_schema && required_schema->type == JsonValueType::ARRAY) {
			for (auto &required : required_schema->array_value) {
				if (required.type != JsonValueType::STRING) {
					continue;
				}
				if (value.object_value.find(required.string_value) == value.object_value.end()) {
					error = JsonPathChild(path, required.string_value) + " is required";
					return false;
				}
			}
		}
		auto property_names_schema = ObjectField(schema, "propertyNames");
		if (property_names_schema) {
			for (auto &property : value.object_value) {
				JsonValue property_name;
				property_name.type = JsonValueType::STRING;
				property_name.string_value = property.first;
				if (!ValidateJsonValueAgainstSchema(property_name, *property_names_schema,
				                                    JsonPathChild(path, property.first), error, context)) {
					return false;
				}
			}
		}
		if (properties_schema && properties_schema->type == JsonValueType::OBJECT) {
			for (auto &property_schema : properties_schema->object_value) {
				auto property = value.object_value.find(property_schema.first);
				if (property != value.object_value.end() &&
				    !ValidateJsonValueAgainstSchema(property->second, property_schema.second,
				                                    JsonPathChild(path, property_schema.first), error, context)) {
					return false;
				}
			}
		}
		if (pattern_properties_schema && pattern_properties_schema->type == JsonValueType::OBJECT) {
			for (auto &property : value.object_value) {
				for (auto &pattern_schema : pattern_properties_schema->object_value) {
					if (!RegexMatches(property.first, pattern_schema.first, JsonPathChild(path, property.first),
					                  context)) {
						continue;
					}
					if (additional_schema) {
						matched_pattern_properties.insert(property.first);
					}
					if (!ValidateJsonValueAgainstSchema(property.second, pattern_schema.second,
					                                    JsonPathChild(path, property.first), error, context)) {
						return false;
					}
				}
			}
		}
		// "dependencies" is the name of both keywords before draft 2019-09.
		for (std::string keyword : {"dependentRequired", "dependentSchemas", "dependencies"}) {
			auto dependencies = ObjectField(schema, keyword);
			if (!dependencies || dependencies->type != JsonValueType::OBJECT) {
				continue;
			}
			for (auto &dependency : dependencies->object_value) {
				if (value.object_value.find(dependency.first) == value.object_value.end()) {
					continue;
				}
				for (auto &required : dependency.second.array_value) {
					if (required.type == JsonValueType::STRING &&
					    value.object_value.find(required.string_value) == value.object_value.end()) {
						error = JsonPathChild(path, required.string_value) + " is required by " + keyword;
						return false;
					}
				}
				std::string child_error;
				if (!ValidateJsonValueAgainstSchema(value, dependency.second, path, child_error, context)) {
					error = path + " failed the schema in " + keyword + " for " + dependency.first + ": " + child_error;
					return false;
				}
			}
		}
		if (additional_schema) {
			for (auto &property : value.object_value) {
				auto declared =
				    properties_schema && properties_schema->type == JsonValueType::OBJECT &&
				    properties_schema->object_value.find(property.first) != properties_schema->object_value.end();
				if (declared || matched_pattern_properties.find(property.first) != matched_pattern_properties.end()) {
					continue;
				}
				if (additional_schema->type == JsonValueType::BOOLEAN && !additional_schema->boolean_value) {
					error = JsonPathChild(path, property.first) + " is not allowed by additionalProperties";
					return false;
				}
				if (!ValidateJsonValueAgainstSchema(property.second, *additional_schema,
				                                    JsonPathChild(path, property.first), error, context)) {
					return false;
				}
			}
		}
	}
	if (value.type == JsonValueType::ARRAY) {
		int64_t item_limit;
		if (SchemaNonNegativeIntegerField(schema, "minItems", item_limit) &&
		    value.array_value.size() < static_cast<idx_t>(item_limit)) {
			error = path + " must have at least " + std::to_string(item_limit) + " items";
			return false;
		}
		if (SchemaNonNegativeIntegerField(schema, "maxItems", item_limit) &&
		    value.array_value.size() > static_cast<idx_t>(item_limit)) {
			error = path + " must have at most " + std::to_string(item_limit) + " items";
			return false;
		}
		auto unique_items_schema = ObjectField(schema, "uniqueItems");
		if (unique_items_schema && unique_items_schema->type == JsonValueType::BOOLEAN &&
		    unique_items_schema->boolean_value) {
			std::unordered_map<size_t, std::vector<const JsonValue *>> seen_items;
			seen_items.reserve(value.array_value.size());
			for (idx_t i = 0; i < value.array_value.size(); i++) {
				auto &same_hash_items = seen_items[JsonValueHash(value.array_value[i])];
				for (auto earlier : same_hash_items) {
					if (JsonValueEquals(*earlier, value.array_value[i])) {
						error = JsonPathIndex(path, i) + " duplicates an earlier item";
						return false;
					}
				}
				same_hash_items.push_back(&value.array_value[i]);
			}
		}
		// A tuple lists one schema per position in "prefixItems", or in an "items" array before draft 2020-12. The
		// remaining elements then follow "items" or "additionalItems".
		auto items_schema = ObjectField(schema, "items");
		auto tuple_schema = ObjectField(schema, "prefixItems");
		if (items_schema && items_schema->type == JsonValueType::ARRAY) {
			tuple_schema = items_schema;
			items_schema = ObjectField(schema, "additionalItems");
		}
		idx_t tuple_size =
		    tuple_schema && tuple_schema->type == JsonValueType::ARRAY ? tuple_schema->array_value.size() : 0;
		for (idx_t i = 0; i < value.array_value.size(); i++) {
			auto item_schema = i < tuple_size ? &tuple_schema->array_value[i] : items_schema;
			if (item_schema && !ValidateJsonValueAgainstSchema(value.array_value[i], *item_schema,
			                                                   JsonPathIndex(path, i), error, context)) {
				return false;
			}
		}
		auto contains_schema = ObjectField(schema, "contains");
		if (contains_schema) {
			idx_t matches = 0;
			for (auto &item : value.array_value) {
				std::string child_error;
				if (ValidateJsonValueAgainstSchema(item, *contains_schema, path, child_error, context)) {
					matches++;
				}
			}
			int64_t contains_limit = 1;
			SchemaNonNegativeIntegerField(schema, "minContains", contains_limit);
			if (matches < static_cast<idx_t>(contains_limit)) {
				error = path + " must contain at least " + std::to_string(contains_limit) + " matching items";
				return false;
			}
			if (SchemaNonNegativeIntegerField(schema, "maxContains", contains_limit) &&
			    matches > static_cast<idx_t>(contains_limit)) {
				error = path + " must contain at most " + std::to_string(contains_limit) + " matching items";
				return false;
			}
		}
	}
	return true;
}

} // namespace

bool ValidateJsonDocument(const std::string &input, std::string &error) {
	JsonValue value;
	return ParseJsonValueDocument(input, value, error);
}

bool ExtractJsonSchemaProperties(const std::string &schema, std::vector<JsonSchemaProperty> &properties,
                                 std::string &error) {
	JsonValue schema_value;
	if (!ParseJsonValueDocument(schema, schema_value, error)) {
		error = "schema is not valid JSON: " + error;
		return false;
	}
	if (schema_value.type != JsonValueType::OBJECT) {
		error = "schema must be a JSON object";
		return false;
	}
	auto &root_schema = *ResolveSchemaNode(schema_value, &schema_value);
	auto root_type = ObjectField(root_schema, "type");
	JsonValue object_value;
	object_value.type = JsonValueType::OBJECT;
	if (root_type && !SchemaTypeAllows(*root_type, object_value)) {
		error = "schema root type must allow object";
		return false;
	}
	auto properties_schema = ObjectField(root_schema, "properties");
	if (!properties_schema || properties_schema->type != JsonValueType::OBJECT ||
	    properties_schema->object_value.empty()) {
		error = "schema must define at least one top-level object property";
		return false;
	}
	SchemaExpansion expansion;
	ExtractSchemaPropertyList(schema_value, root_schema, properties, expansion);
	if (expansion.too_large) {
		properties.clear();
		error = "schema expands to more than " + std::to_string(MAX_SCHEMA_COLUMN_PROPERTIES) +
		        " properties; reduce nested \"$ref\" reuse";
		return false;
	}
	return true;
}

static JsonExtractedValue ExtractJsonValue(const JsonValue &value) {
	JsonExtractedValue extracted;
	extracted.json_value = JsonValueToJson(value);
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		extracted.kind = JsonExtractedKind::NULL_VALUE;
		break;
	case JsonValueType::BOOLEAN:
		extracted.kind = JsonExtractedKind::BOOLEAN;
		extracted.boolean_value = value.boolean_value;
		break;
	case JsonValueType::NUMBER:
		extracted.kind = JsonExtractedKind::NUMBER;
		extracted.number_value = value.number_value;
		extracted.number_is_integer = IsJsonInteger(value);
		if (extracted.number_is_integer) {
			extracted.json_value = ExactIntegerText(value);
		}
		break;
	case JsonValueType::STRING:
		extracted.kind = JsonExtractedKind::STRING;
		extracted.string_value = value.string_value;
		break;
	case JsonValueType::ARRAY:
		extracted.kind = JsonExtractedKind::ARRAY;
		for (auto &item : value.array_value) {
			auto child = ExtractJsonValue(item);
			if (item.type == JsonValueType::STRING) {
				extracted.string_array.push_back(item.string_value);
			}
			extracted.array_values.push_back(std::move(child));
		}
		if (extracted.string_array.size() != extracted.array_values.size()) {
			extracted.string_array.clear();
		}
		break;
	case JsonValueType::OBJECT:
		extracted.kind = JsonExtractedKind::OBJECT;
		for (auto &entry : value.object_value) {
			extracted.object_values.emplace_back(entry.first, ExtractJsonValue(entry.second));
		}
		break;
	}
	return extracted;
}

bool ExtractJsonObjectFields(const std::string &input, const std::vector<std::string> &field_names,
                             std::vector<JsonExtractedValue> &values, std::string &error) {
	JsonValue value;
	if (!ParseJsonValueDocument(input, value, error)) {
		return false;
	}
	if (value.type != JsonValueType::OBJECT) {
		error = "expected top-level JSON object";
		return false;
	}
	values.clear();
	values.reserve(field_names.size());
	for (auto &field_name : field_names) {
		JsonExtractedValue extracted;
		auto field = value.object_value.find(field_name);
		if (field == value.object_value.end()) {
			values.push_back(std::move(extracted));
			continue;
		}
		extracted = ExtractJsonValue(field->second);
		values.push_back(std::move(extracted));
	}
	return true;
}

bool ExtractJsonStringArray(const std::string &input, std::vector<std::string> &values, std::string &error) {
	JsonValue value;
	if (!ParseJsonValueDocument(input, value, error)) {
		return false;
	}
	if (value.type != JsonValueType::ARRAY) {
		error = "expected top-level JSON array";
		return false;
	}
	values.clear();
	values.reserve(value.array_value.size());
	for (auto &item : value.array_value) {
		if (item.type != JsonValueType::STRING) {
			error = "expected JSON array entries to be strings";
			values.clear();
			return false;
		}
		values.push_back(item.string_value);
	}
	return true;
}

bool ExtractJsonLabels(const std::string &input, std::vector<std::string> &labels, std::string &error) {
	JsonValue value;
	std::string parse_error;
	if (!ParseJsonValueDocument(input, value, parse_error) ||
	    (value.type != JsonValueType::ARRAY && value.type != JsonValueType::OBJECT)) {
		return false;
	}
	labels.clear();
	if (value.type == JsonValueType::OBJECT) {
		error = "labels must be a JSON array and not a JSON object. A MAP of label to description also works";
		return true;
	}
	for (auto &item : value.array_value) {
		if (item.type == JsonValueType::ARRAY || item.type == JsonValueType::OBJECT) {
			error = "labels in a JSON array must be texts, numbers or booleans";
			labels.clear();
			return true;
		}
		labels.push_back(item.type == JsonValueType::STRING    ? item.string_value
		                 : item.type == JsonValueType::NUMBER  ? item.number_text
		                 : item.type == JsonValueType::BOOLEAN ? (item.boolean_value ? "true" : "false")
		                                                       : "");
	}
	return true;
}

bool ValidateJsonAgainstSchema(const std::string &input, const std::string &schema, std::string &error) {
	JsonValue value;
	JsonValue schema_value;
	if (!ParseJsonValueDocument(input, value, error)) {
		return false;
	}
	if (!ParseJsonValueDocument(schema, schema_value, error)) {
		error = "schema is not valid JSON: " + error;
		return false;
	}
	if (schema_value.type != JsonValueType::OBJECT) {
		error = "schema must be a JSON object";
		return false;
	}
	SchemaValidationContext context {schema_value, {}, {}, 0};
	auto valid = ValidateJsonValueAgainstSchema(value, schema_value, "$", error, context);
	if (!context.schema_error.empty()) {
		error = context.schema_error;
		return false;
	}
	return valid;
}

bool EvalJsonMatches(const string &expected, const string *actual) {
	// Reuse the schema validator’s exact numeric comparisons and depth limit.
	JsonValue reference, prediction;
	string error;
	if (expected.find('\0') != string::npos || !ParseJsonValueDocument(expected, reference, error, true)) {
		return false;
	}
	return !actual || (actual->find('\0') == string::npos && ParseJsonValueDocument(*actual, prediction, error, true) &&
	                   JsonValueEquals(reference, prediction));
}

} // namespace duckdb_ai
} // namespace duckdb
