#pragma once

#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/execution/expression_executor.hpp"

#include <cmath>

namespace duckdb {
namespace duckdb_ai {

//! Only a fixed number of buckets per group is needed, independent of input size.
struct BinaryMetricsState {
	struct Bucket {
		double probability_sum;
		uint64_t positives;
	};
	Bucket bins[10];
	uint64_t labelled;
	uint64_t answered;
	uint64_t true_positive;
	uint64_t false_positive;
	uint64_t false_negative;
	double squared_error;
};

struct BinaryMetricsBindData : public FunctionData {
	double threshold = 0.5;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<BinaryMetricsBindData>(*this);
	}
	bool Equals(const FunctionData &other) const override {
		return threshold == other.Cast<BinaryMetricsBindData>().threshold;
	}
};

struct BinaryMetricsOperation {
	static unique_ptr<FunctionData> Bind(BindAggregateFunctionInput &input) {
		auto data = make_uniq<BinaryMetricsBindData>();
		auto &arguments = input.GetArguments();
		if (arguments.size() == 3) {
			auto &expr = *arguments[2];
			if (expr.HasParameter()) {
				// DuckDB binds again once the parameter has a value.
				throw ParameterNotResolvedException();
			}
			if (!expr.IsFoldable()) {
				throw BinderException("ai_evaluate_binary threshold must be constant");
			}
			auto value = ExpressionExecutor::EvaluateScalar(input.GetClientContext(), expr);
			if (value.IsNull()) {
				throw BinderException("ai_evaluate_binary threshold must not be NULL");
			}
			data->threshold = DoubleValue::Get(value.DefaultCastAs(LogicalType::DOUBLE));
			if (!std::isfinite(data->threshold) || data->threshold < 0 || data->threshold > 1) {
				throw BinderException("ai_evaluate_binary threshold must be between 0 and 1");
			}
		}
		return std::move(data);
	}

	static bool IgnoreNull() {
		return false;
	}

	template <class STATE>
	static void Initialize(STATE &state) {
		state = STATE {};
	}

	template <class A, class B, class STATE, class OP>
	static void Operation(STATE &state, const A &label, const B &probability, AggregateBinaryInput &input) {
		if (!input.left_mask.RowIsValid(input.lidx)) {
			return;
		}
		state.labelled++;
		if (!input.right_mask.RowIsValid(input.ridx)) {
			return;
		}
		if (!std::isfinite(probability) || probability < 0 || probability > 1) {
			throw InvalidInputException("ai_evaluate_binary probability must be between 0 and 1");
		}
		auto threshold = input.input.bind_data->Cast<BinaryMetricsBindData>().threshold;
		auto positive = probability >= threshold;
		state.answered++;
		state.true_positive += positive && label;
		state.false_positive += positive && !label;
		state.false_negative += !positive && label;
		auto residual = probability - (label ? 1.0 : 0.0);
		state.squared_error += residual * residual;
		auto &bin = state.bins[probability == 1 ? 9 : static_cast<idx_t>(probability * 10)];
		bin.positives += label;
		bin.probability_sum += probability;
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		target.labelled += source.labelled;
		target.answered += source.answered;
		target.true_positive += source.true_positive;
		target.false_positive += source.false_positive;
		target.false_negative += source.false_negative;
		target.squared_error += source.squared_error;
		for (idx_t i = 0; i < 10; i++) {
			target.bins[i].positives += source.bins[i].positives;
			target.bins[i].probability_sum += source.bins[i].probability_sum;
		}
	}

	static Value Ratio(double numerator, uint64_t denominator) {
		return denominator ? Value::DOUBLE(numerator / static_cast<double>(denominator)) : Value(LogicalType::DOUBLE);
	}

	template <class STATE>
	static void Finalize(STATE &state, AggregateFinalizeData &data) {
		double calibration_error = 0;
		for (auto &bin : state.bins) {
			calibration_error += std::fabs(bin.probability_sum - static_cast<double>(bin.positives));
		}
		auto tp = state.true_positive;
		auto fp = state.false_positive;
		auto fn = state.false_negative;
		vector<Value> fields;
		fields.push_back(Value::UBIGINT(state.labelled));
		fields.push_back(Value::UBIGINT(state.answered));
		fields.push_back(Ratio(static_cast<double>(state.answered), state.labelled));
		fields.push_back(Ratio(static_cast<double>(state.answered - fp - fn), state.answered));
		fields.push_back(Ratio(static_cast<double>(tp), tp + fp));
		fields.push_back(Ratio(static_cast<double>(tp), tp + fn));
		fields.push_back(Ratio(state.squared_error, state.answered));
		fields.push_back(Ratio(calibration_error, state.answered));
		data.result.SetValue(data.result_idx, Value::STRUCT(data.result.GetType(), std::move(fields)));
	}

	static AggregateFunction Function(bool with_threshold) {
		child_list_t<LogicalType> fields;
		fields.emplace_back("labelled", LogicalType::UBIGINT);
		fields.emplace_back("answered", LogicalType::UBIGINT);
		for (auto name : {"coverage", "accuracy", "precision", "recall", "brier_score", "ece"}) {
			fields.emplace_back(name, LogicalType::DOUBLE);
		}
		vector<LogicalType> arguments {LogicalType::BOOLEAN, LogicalType::DOUBLE};
		if (with_threshold) {
			arguments.emplace_back(LogicalType::DOUBLE);
		}
		using State = BinaryMetricsState;
		using Op = BinaryMetricsOperation;
		auto function = AggregateFunction(
		    Identifier("ai_evaluate_binary"), arguments, LogicalType::STRUCT(std::move(fields)),
		    AggregateFunction::StateSize<State>, AggregateFunction::StateInitialize<State, Op>,
		    AggregateFunction::BinaryScatterUpdate<State, bool, double, Op>, AggregateFunction::StateCombine<State, Op>,
		    AggregateFunction::StateVoidFinalize<State, Op>, FunctionNullHandling::SPECIAL_HANDLING, nullptr, Bind);
		function.SetFallible();
		return function;
	}
};

} // namespace duckdb_ai
} // namespace duckdb
