#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/double_cast_operator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "re2/re2.h"
#include "duckdb_ai_evals.hpp"

#include <cmath>
#include <string>

namespace duckdb {
namespace duckdb_ai {

namespace eval_detail {

inline bool IsAsciiSpace(char value) {
	return value == ' ' || value == '\t' || value == '\n' || value == '\r' || value == '\f' || value == '\v';
}

inline std::string TrimAscii(const std::string &value) {
	idx_t begin = 0;
	while (begin < value.size() && IsAsciiSpace(value[begin])) {
		begin++;
	}
	idx_t end = value.size();
	while (end > begin && IsAsciiSpace(value[end - 1])) {
		end--;
	}
	return value.substr(begin, end - begin);
}

inline std::string LowerAscii(std::string value) {
	for (auto &character : value) {
		if (character >= 'A' && character <= 'Z') {
			character = static_cast<char>(character - 'A' + 'a');
		}
	}
	return value;
}

inline bool ParseFiniteDouble(const std::string &value, double &result) {
	auto trimmed = TrimAscii(value);
	if (trimmed.empty()) {
		return false;
	}
	return TryDoubleCast<double>(trimmed.c_str(), trimmed.size(), result, false) && std::isfinite(result);
}

inline bool RegexMatches(const std::string &actual, const std::string &pattern) {
	duckdb_re2::RE2 regex(pattern);
	return regex.ok() && duckdb_re2::RE2::PartialMatch(duckdb_re2::StringPiece(actual.data(), actual.size()), regex);
}

inline bool IsKnownGrader(const std::string &grader) {
	return grader == "exact" || grader == "normalized" || grader == "contains" || grader == "regex" ||
	       grader == "numeric" || grader == "json" || grader == "boolean";
}

} // namespace eval_detail

inline void ValidateEvalGrader(const std::string &grader, const std::string &expected, double tolerance) {
	auto normalized_grader = eval_detail::LowerAscii(eval_detail::TrimAscii(grader));
	if (!eval_detail::IsKnownGrader(normalized_grader)) {
		throw BinderException(
		    "ai_eval_score grader must be exact, normalized, contains, regex, numeric, json, or boolean");
	}
	if (!std::isfinite(tolerance) || tolerance < 0) {
		throw BinderException("ai_eval_score tolerance must be finite and non-negative");
	}
	if ((normalized_grader == "regex" || normalized_grader == "contains") && expected.empty()) {
		throw BinderException("ai_eval_score requires a nonempty pattern");
	}
	if (normalized_grader == "regex") {
		duckdb_re2::RE2::Options options;
		options.set_log_errors(false);
		duckdb_re2::RE2 regex(expected, options);
		if (!regex.ok()) {
			throw BinderException("ai_eval_score regex grader expected value is invalid: %s", regex.error());
		}
	} else if (normalized_grader == "numeric") {
		double number;
		if (!eval_detail::ParseFiniteDouble(expected, number)) {
			throw BinderException("ai_eval_score numeric grader expected value must be finite");
		}
	} else if (normalized_grader == "json") {
		if (!EvalJsonMatches(expected, nullptr)) {
			throw BinderException("ai_eval_score json grader expected value must be valid JSON");
		}
	} else if (normalized_grader == "boolean" && expected != "true" && expected != "false") {
		throw BinderException("ai_eval_score boolean grader expected value must be true or false");
	}
}

inline bool GradeEval(const std::string &actual, const std::string &expected, const std::string &grader,
                      double tolerance) {
	auto normalized_grader = eval_detail::LowerAscii(eval_detail::TrimAscii(grader));
	ValidateEvalGrader(normalized_grader, expected, tolerance);
	if (normalized_grader == "exact") {
		return actual == expected;
	}
	if (normalized_grader == "normalized") {
		return eval_detail::LowerAscii(eval_detail::TrimAscii(actual)) ==
		       eval_detail::LowerAscii(eval_detail::TrimAscii(expected));
	}
	if (normalized_grader == "contains") {
		return actual.find(expected) != std::string::npos;
	}
	if (normalized_grader == "regex") {
		return eval_detail::RegexMatches(actual, expected);
	}
	if (normalized_grader == "numeric") {
		double actual_number;
		double expected_number;
		return eval_detail::ParseFiniteDouble(actual, actual_number) &&
		       eval_detail::ParseFiniteDouble(expected, expected_number) &&
		       std::fabs(actual_number - expected_number) <= tolerance;
	}
	if (normalized_grader == "json") {
		return EvalJsonMatches(expected, &actual);
	}
	return actual == expected;
}

inline void EvalScoreFunction(DataChunk &args, ExpressionState &, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto actual = args.GetValue(0, row);
		auto expected = args.GetValue(1, row);
		if (actual.IsNull() || expected.IsNull()) {
			result.SetValue(row, Value());
			continue;
		}
		std::string grader = "exact";
		if (args.ColumnCount() > 2) {
			auto grader_value = args.GetValue(2, row);
			if (grader_value.IsNull()) {
				result.SetValue(row, Value());
				continue;
			}
			grader = StringValue::Get(grader_value);
		}
		double tolerance = 0;
		if (args.ColumnCount() > 3) {
			auto tolerance_value = args.GetValue(3, row);
			if (tolerance_value.IsNull()) {
				result.SetValue(row, Value());
				continue;
			}
			tolerance = DoubleValue::Get(tolerance_value);
		}
		result.SetValue(row, Value::BOOLEAN(GradeEval(EvalText(actual), EvalText(expected), grader, tolerance)));
	}
}

} // namespace duckdb_ai
} // namespace duckdb
