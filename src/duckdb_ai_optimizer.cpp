// Changes query plans so that fewer rows cost a model call. The results stay the same.

#include "duckdb_ai_optimizer.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/window/rows_functions.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_dependent_join.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include <algorithm>

namespace duckdb {
namespace duckdb_ai {

namespace {

//! Returns whether a function or aggregate sends requests to a model. Local functions such as ai_count_tokens() are not
//! volatile.
template <class FUNCTION>
bool IsModelFunction(const FUNCTION &function) {
	return function.GetStability() == FunctionStability::VOLATILE &&
	       StringUtil::StartsWith(function.GetName().GetIdentifierName(), "ai_");
}

//! Returns the body of the lambda in a call such as list_transform(parts, lambda part: ai_complete(part)).
optional_ptr<const Expression> GetLambda(const BoundFunctionExpression &call) {
	if (!call.Function().HasBindLambdaCallback() || !call.BindInfo()) {
		return nullptr;
	}
	return call.BindInfo()->Cast<LambdaFunctionData>().GetLambdaExpression().get();
}

bool CallsModel(const Expression &expression);

//! Returns whether the call sends requests to a model, apart from its arguments.
bool IsModelCall(const Expression &expression) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_AGGREGATE:
		return IsModelFunction(expression.Cast<BoundAggregateExpression>().Function());
	case ExpressionClass::BOUND_FUNCTION: {
		auto &call = expression.Cast<BoundFunctionExpression>();
		auto lambda = GetLambda(call);
		return IsModelFunction(call.Function()) || (lambda && CallsModel(*lambda));
	}
	default:
		return false;
	}
}

//! Returns whether the expression sends a request to a model for each row.
bool CallsModel(const Expression &expression) {
	bool calls_model = IsModelCall(expression);
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { calls_model = calls_model || CallsModel(child); });
	return calls_model;
}

bool CallsModel(const LogicalOperator &op) {
	bool calls_model = false;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *expression) { calls_model = calls_model || CallsModel(**expression); });
	return calls_model;
}

bool IsProjection(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_PROJECTION;
}

bool IsFilter(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_FILTER;
}

//! Returns whether the operator has a subquery that DuckDB did not plan yet. It can read any column below.
bool HasSubquery(const LogicalOperator &op) {
	bool has_subquery = false;
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
		has_subquery = has_subquery || (*expression)->HasSubquery();
	});
	return has_subquery;
}

bool HasOneRow(const LogicalOperator &op);

//! Returns whether the join looks up one row of a table by its row id. DuckDB makes such a join of
//! SELECT question FROM prompts ORDER BY version DESC LIMIT 1.
bool FindsOneRow(const LogicalComparisonJoin &join) {
	auto &table = *join.children[0];
	if (join.join_type != JoinType::SEMI || table.type != LogicalOperatorType::LOGICAL_GET ||
	    !HasOneRow(*join.children[1])) {
		return false;
	}
	auto &columns = table.Cast<LogicalGet>().GetColumnIds();
	return std::any_of(join.conditions.begin(), join.conditions.end(), [&](const JoinCondition &condition) {
		return condition.IsComparison() && condition.GetComparisonType() == ExpressionType::COMPARE_EQUAL &&
		       condition.GetLHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		       columns[condition.GetLHS().Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex()]
		           .IsRowIdColumn();
	});
}

//! Returns whether the plan has at most one row, as SELECT max(id) FROM done does.
bool HasOneRow(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		auto &aggregate = op.Cast<LogicalAggregate>();
		return aggregate.groups.empty() && aggregate.grouping_sets.empty();
	}
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		return true;
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		return op.Cast<LogicalExpressionGet>().expressions.size() == 1 && HasOneRow(*op.children[0]);
	case LogicalOperatorType::LOGICAL_LIMIT: {
		auto &limit = op.Cast<LogicalLimit>().limit_val;
		return (limit.Type() == LimitNodeType::CONSTANT_VALUE && limit.GetConstantValue() <= 1) ||
		       HasOneRow(*op.children[0]);
	}
	case LogicalOperatorType::LOGICAL_TOP_N:
		return op.Cast<LogicalTopN>().limit <= 1;
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		return HasOneRow(*op.children[0]);
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return HasOneRow(*op.children[0]) && HasOneRow(*op.children[1]);
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		return FindsOneRow(op.Cast<LogicalComparisonJoin>());
	default:
		return false;
	}
}

//! Returns whether a plan with at most one row can also have none, as SELECT max(id) FROM done HAVING max(id) < 5 does.
bool CanBeEmpty(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		return false;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return std::any_of(op.children.begin(), op.children.end(),
		                   [](const unique_ptr<LogicalOperator> &child) { return CanBeEmpty(*child); });
	default:
		return true;
	}
}

//! Returns whether the operator is the join of a correlated subquery, which reads columns of the first input.
bool IsDependentJoin(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_DEPENDENT_JOIN;
}

//! Returns whether the operator is a join on conditions. DuckDB also plans subqueries as such joins.
bool IsJoin(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	       op.type == LogicalOperatorType::LOGICAL_ANY_JOIN || IsDependentJoin(op);
}

//! Returns the input whose rows the operator hands on, each at most once and with all columns. It can add columns.
optional_idx GetSource(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_SAMPLE:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_WINDOW:
		return 0;
	case LogicalOperatorType::LOGICAL_DISTINCT:
		return op.Cast<LogicalDistinct>().distinct_type == DistinctType::DISTINCT_ON ? 0 : optional_idx();
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		// The first input is a common table expression, the second one the query that reads it.
		return 1;
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
		break;
	default:
		return optional_idx();
	}
	auto join_type = IsJoin(op) ? op.Cast<LogicalJoin>().join_type : JoinType::INNER;
	switch (join_type) {
	case JoinType::ANTI:
	case JoinType::MARK:
	case JoinType::SEMI:
	case JoinType::SINGLE:
		return 0;
	case JoinType::RIGHT_ANTI:
	case JoinType::RIGHT_SEMI:
		return 1;
	case JoinType::INNER:
	case JoinType::LEFT:
		if (HasOneRow(*op.children[1])) {
			return 0;
		}
		// The second input of a dependent join reads columns of the first.
		return join_type == JoinType::INNER && !IsDependentJoin(op) && HasOneRow(*op.children[0]) ? 1 : optional_idx();
	default:
		return optional_idx();
	}
}

//! Returns whether the operator leaves out rows of the input that it hands on.
bool DropsRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_DISTINCT:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_SAMPLE:
	case LogicalOperatorType::LOGICAL_TOP_N:
		return GetSource(op).IsValid();
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		// WHERE (SELECT sum(cost) FROM spent) < 10 becomes a single row that can be missing.
		return GetSource(op).IsValid() && CanBeEmpty(*op.children[1 - GetSource(op).GetIndex()]);
	case LogicalOperatorType::LOGICAL_FILTER:
		// A filter without conditions only selects columns.
		return !op.expressions.empty();
	default:
		break;
	}
	if (!IsJoin(op) || !GetSource(op).IsValid()) {
		return false;
	}
	auto join_type = op.Cast<LogicalJoin>().join_type;
	return join_type != JoinType::LEFT && join_type != JoinType::MARK && join_type != JoinType::SINGLE;
}

using ColumnVisitor = std::function<void(const BoundColumnRefExpression &column)>;

void VisitColumns(const Expression &expression, const ColumnVisitor &visitor) {
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(expression,
	                                                              [&](const BoundColumnRefExpression &column) {
		                                                              // Skip the columns that a correlated subquery
		                                                              // reads from the query around it.
		                                                              if (column.Depth() == 0) {
			                                                              visitor(column);
		                                                              }
	                                                              });
}

bool ReadsColumn(const Expression &expression, const column_binding_set_t &columns) {
	bool reads_column = false;
	VisitColumns(expression, [&](const BoundColumnRefExpression &column) {
		reads_column = reads_column || columns.count(column.Binding());
	});
	return reads_column;
}

//! Returns whether the expression calls a model or reads a column that does.
bool NeedsModel(const Expression &expression, const column_binding_set_t &model_columns) {
	return CallsModel(expression) || ReadsColumn(expression, model_columns);
}

//! Adds the columns of a projection that need a model.
void AddModelColumns(const LogicalOperator &projection, column_binding_set_t &model_columns) {
	auto table_index = projection.Cast<LogicalProjection>().table_index;
	for (idx_t i = 0; i < projection.expressions.size(); i++) {
		if (NeedsModel(*projection.expressions[i], model_columns)) {
			model_columns.insert(ColumnBinding(table_index, ProjectionIndex(i)));
		}
	}
}

//! Returns whether the call can fail for some values, as id::TINYINT does. A model accepts any text.
bool CanFail(const BoundFunctionExpression &call) {
	if (call.Function().GetErrorMode() == FunctionErrors::CANNOT_ERROR || IsModelFunction(call.Function())) {
		return false;
	}
	auto &name = call.Function().GetName().GetIdentifierName();
	if (StringUtil::StartsWith(name, "__internal_")) {
		return false;
	}
	for (auto prefix : {"array_extract", "array_slice", "left", "regexp_", "right", "substr"}) {
		if (StringUtil::StartsWith(name, prefix)) {
			// These accept any text, but another argument can be wrong, such as the pattern of a row.
			auto &arguments = call.GetChildren();
			return std::any_of(arguments.begin() + 1, arguments.end(),
			                   [](const unique_ptr<Expression> &argument) { return !argument->IsFoldable(); });
		}
	}
	return true;
}

//! Returns whether the call reads text from a column and can fail for some texts, as body::INTEGER does.
bool CanFailOnText(const BoundFunctionExpression &call) {
	if (!CanFail(call)) {
		return false;
	}
	bool reads_text = false;
	ExpressionIterator::EnumerateChildren(call, [&](const Expression &argument) {
		if (TypeVisitor::Contains(argument.GetReturnType(), [](const LogicalType &type) {
			    return (type.id() == LogicalTypeId::VARCHAR && !type.IsJSONType()) || type.id() == LogicalTypeId::BLOB;
		    })) {
			// Also count the columns that a correlated subquery reads from the query around it.
			ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			    argument, [&](const BoundColumnRefExpression &) { reads_text = true; });
		}
	});
	return reads_text;
}

bool CanFailOnText(const Expression &expression) {
	bool can_fail = expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	                CanFailOnText(expression.Cast<BoundFunctionExpression>());
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { can_fail = can_fail || CanFailOnText(child); });
	return can_fail;
}

bool CanFailOnText(const LogicalOperator &op) {
	bool can_fail = false;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *expression) { can_fail = can_fail || CanFailOnText(**expression); });
	return can_fail;
}

bool CanFail(const Expression &expression) {
	if (expression.GetExpressionType() == ExpressionType::OPERATOR_TRY) {
		return false;
	}
	bool can_fail = expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	                CanFail(expression.Cast<BoundFunctionExpression>());
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { can_fail = can_fail || CanFail(child); });
	return can_fail;
}

bool CanFail(const TableFilter &filter) {
	return filter.filter_type == TableFilterType::EXPRESSION_FILTER && CanFail(*filter.Cast<ExpressionFilter>().expr);
}

//! Returns whether the operator can fail for some rows.
bool CanFail(const LogicalOperator &op) {
	// A scalar subquery must not find 2 rows.
	bool can_fail = IsJoin(op) && op.Cast<LogicalJoin>().join_type == JoinType::SINGLE;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *expression) { can_fail = can_fail || CanFail(**expression); });
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		// DuckDB moves conditions into the scan of a table.
		auto &filters = op.Cast<LogicalGet>().table_filters;
		for (auto &entry : filters) {
			can_fail = can_fail || CanFail(entry.Filter());
		}
		for (auto &filter : filters.GetMultiColumnFilters()) {
			can_fail = can_fail || CanFail(*filter);
		}
	}
	return can_fail;
}

//! Returns whether the check is true for an operator of the plan.
bool HasOperator(const LogicalOperator &plan, const std::function<bool(const LogicalOperator &)> &check) {
	return check(plan) ||
	       std::any_of(plan.children.begin(), plan.children.end(),
	                   [&](const unique_ptr<LogicalOperator> &child) { return HasOperator(*child, check); });
}

bool PlanCallsModel(const LogicalOperator &plan) {
	return HasOperator(plan, [](const LogicalOperator &op) { return CallsModel(op); });
}

bool IsReference(const LogicalOperator &op, TableIndex cte_index) {
	return op.type == LogicalOperatorType::LOGICAL_CTE_REF && op.Cast<LogicalCTERef>().cte_index == cte_index;
}

//! Counts the references to a common table expression.
idx_t CountReferences(const LogicalOperator &plan, TableIndex cte_index) {
	idx_t count = IsReference(plan, cte_index) ? 1 : 0;
	for (auto &child : plan.children) {
		count += CountReferences(*child, cte_index);
	}
	return count;
}

//! Returns whether a child of the operator belongs to the input of a correlated subquery, if the operator does or not.
bool IsSubqueryInput(const LogicalOperator &op, idx_t child_index, bool is_input) {
	if (IsDependentJoin(op)) {
		return child_index == 0;
	}
	return is_input && (op.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE || child_index == 1);
}

//! Finds the reference to a common table expression in the input of a correlated subquery.
optional_ptr<unique_ptr<LogicalOperator>> FindReference(LogicalOperator &plan, TableIndex cte_index, bool is_input) {
	for (idx_t i = 0; i < plan.children.size(); i++) {
		auto &child = plan.children[i];
		bool child_is_input = IsSubqueryInput(plan, i, is_input);
		if (child_is_input && IsReference(*child, cte_index)) {
			return child;
		}
		auto reference = FindReference(*child, cte_index, child_is_input);
		if (reference) {
			return reference;
		}
	}
	return nullptr;
}

//! Puts common table expressions in the place of their only reference if that is the input of a correlated subquery.
//! DuckDB's optimizer does that too, but too late: the input would keep its model calls or even repeat them.
void InlineTables(unique_ptr<LogicalOperator> &plan, bool is_input) {
	for (idx_t i = 0; i < plan->children.size(); i++) {
		InlineTables(plan->children[i], IsSubqueryInput(*plan, i, is_input));
	}
	if (plan->type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		return;
	}
	auto &table = plan->Cast<LogicalMaterializedCTE>();
	if (table.materialize == CTEMaterialize::CTE_MATERIALIZE_ALWAYS || !table.correlated_columns.empty() ||
	    table.children[0]->HasSideEffects() || HasOperator(table, HasSubquery) ||
	    CountReferences(table, table.table_index) != 1) {
		return;
	}
	auto reference = FindReference(table, table.table_index, is_input);
	if (reference) {
		auto table_index = (*reference)->Cast<LogicalCTERef>().table_index;
		*reference = LogicalProjection::CreateIdentity(table_index, std::move(table.children[0]));
		InlineTables(*reference, true);
		plan = std::move(table.children[1]);
	}
}

//! Finds the columns of a plan that the operators above it read, from the last operator up. Returns false if they can
//! read any column.
bool FindUsedColumns(const vector<reference<LogicalOperator>> &operators, column_binding_set_t &used_columns) {
	for (idx_t i = operators.size(); i-- > 0;) {
		auto &op = operators[i].get();
		// Operators above a projection or an aggregate only see the columns that these compute.
		bool has_own_columns = IsProjection(op) || op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		bool hands_on_columns = GetSource(op).IsValid() || op.type == LogicalOperatorType::LOGICAL_UNNEST;
		// References to a common table expression read its columns by position.
		if (HasSubquery(op) || IsDependentJoin(op) || op.HasProjectionMap() ||
		    op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE || (!has_own_columns && !hands_on_columns)) {
			return false;
		}
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *expression) {
			VisitColumns(**expression,
			             [&](const BoundColumnRefExpression &column) { used_columns.insert(column.Binding()); });
		});
		if (has_own_columns) {
			return true;
		}
	}
	return false;
}

//! Moves model calls above an operator that drops rows. DuckDB computes all columns before it sorts, so
//! SELECT ai_complete(body) FROM t ORDER BY created LIMIT 10 would call the model for every row of t. It checks
//! conditions before joins, so WHERE ai_filter(body, ...) AND id NOT IN (SELECT id FROM done) would do that too.
class LateModelCalls {
public:
	LateModelCalls(Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	               const vector<reference<LogicalOperator>> &parents_p, unique_ptr<LogicalOperator> &plan_p,
	               bool optimized_p)
	    : binder(binder_p), root(root_p), parents(parents_p), plan(plan_p), optimized(optimized_p) {
	}

	void Apply() {
		FindOperators();
		FindModelColumns();
		FindRequiredColumns();
		FindLateCalls();
		FindOutput();
		if (late_conditions.empty() && std::none_of(output.begin(), output.end(), [&](const OutputColumn &column) {
			    return late_columns.count(column.binding);
		    })) {
			return;
		}
		RemoveLateCalls();
		AddLateCalls();
	}

private:
	struct OutputColumn {
		ColumnBinding binding;
		LogicalType type;
	};

	//! The late columns of a projection, or the late conditions of a filter, which have no columns.
	struct LateCalls {
		vector<ColumnBinding> columns;
		vector<unique_ptr<Expression>> expressions;
	};

	//! Finds the operators from the one that drops rows down to the last projection or filter that calls a model.
	void FindOperators() {
		idx_t count = 0;
		reference<LogicalOperator> op = *plan;
		while (!HasSubquery(op)) {
			auto source = IsProjection(op) ? 0 : GetSource(op);
			if (!source.IsValid()) {
				break;
			}
			operators.push_back(op);
			if ((IsProjection(op) || IsFilter(op)) && CallsModel(op.get())) {
				count = operators.size();
			}
			op = *op.get().children[source.GetIndex()];
		}
		if (!optimized) {
			// Conditions below the joins see each row of a table once, before another join repeats it.
			auto &input = op.get();
			can_skip_joins = input.children.size() < 2 && input.type != LogicalOperatorType::LOGICAL_UNNEST &&
			                 std::any_of(operators.begin(), operators.end(), IsDependentJoin) &&
			                 std::all_of(operators.begin(), operators.end(), [&](const LogicalOperator &join) {
				                 return !IsJoin(join) || CanRunFirst(join);
			                 });
		}
		while (operators.size() > count) {
			operators.pop_back();
		}
	}

	void FindModelColumns() {
		for (idx_t op_index = operators.size(); op_index-- > 0;) {
			if (IsProjection(operators[op_index])) {
				AddModelColumns(operators[op_index], model_columns);
			}
		}
	}

	//! Finds the columns that the operators read themselves, such as a sort key, and what these are computed from. A
	//! model condition can wait until the rows are dropped if all operators above it can run before it.
	void FindRequiredColumns() {
		bool can_wait = CanMoveConditions();
		for (auto &op : operators) {
			if (IsProjection(op)) {
				can_wait = RequireColumns(op.get().Cast<LogicalProjection>()) && can_wait;
				continue;
			}
			LogicalOperatorVisitor::EnumerateExpressions(op.get(), [&](unique_ptr<Expression> *expression) {
				if (can_wait && IsFilter(op) && NeedsModel(**expression, model_columns)) {
					waiting_conditions.insert(**expression);
				} else {
					Require(**expression);
				}
			});
			if (IsDependentJoin(op)) {
				for (auto &column : op.get().Cast<LogicalDependentJoin>().correlated_columns) {
					required_columns.insert(column.binding);
				}
			}
			can_wait = can_wait && CanRunFirst(op);
		}
	}

	//! Returns whether model conditions can wait at all.
	bool CanMoveConditions() const {
		// The optimizer moves conditions below joins, so most of them are moved after it. But it also turns the first
		// input of a correlated subquery into a common table expression, which would keep them.
		if (!optimized && !can_skip_joins) {
			return false;
		}
		// A filter must have another condition that drops rows first.
		return !IsFilter(*plan) || std::any_of(plan->expressions.begin(), plan->expressions.end(),
		                                       [&](const unique_ptr<Expression> &condition) {
			                                       return !NeedsModel(*condition, model_columns);
		                                       });
	}

	void Require(const Expression &expression) {
		VisitColumns(expression,
		             [&](const BoundColumnRefExpression &column) { required_columns.insert(column.Binding()); });
	}

	//! Returns whether the projection can run before the model conditions below it.
	bool RequireColumns(const LogicalProjection &projection) {
		bool can_run_first = true;
		for (idx_t i = 0; i < projection.expressions.size(); i++) {
			ColumnBinding column(projection.table_index, ProjectionIndex(i));
			auto &expression = *projection.expressions[i];
			bool is_required = required_columns.count(column) > 0;
			if (is_required) {
				Require(expression);
			}
			bool needs_model = model_columns.count(column) > 0;
			can_run_first =
			    can_run_first && (needs_model ? !is_required : !CanFailOnText(expression) && !expression.IsVolatile());
		}
		return can_run_first;
	}

	//! Returns whether the operator can run before the model conditions below it. It must treat each row on its own and
	//! not rely on these conditions, as WHERE ai_filter(body, 'is a number') AND body::INTEGER IN (...) does.
	bool CanRunFirst(const LogicalOperator &op) const {
		if (!IsFilter(op) && !IsJoin(op) && op.type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT &&
		    op.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
		    op.type != LogicalOperatorType::LOGICAL_ORDER_BY) {
			return false;
		}
		auto source = GetSource(op).GetIndex();
		auto bindings = op.children[source]->GetColumnBindings();
		column_binding_set_t source_columns(bindings.begin(), bindings.end());
		bool can_run_first = true;
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
			if (!waiting_conditions.count(**expression)) {
				can_run_first = can_run_first && !CallsModel(**expression) &&
				                !(ReadsColumn(**expression, source_columns) && CanFailOnText(**expression));
			}
		});
		if (!IsJoin(op)) {
			return can_run_first;
		}
		auto &other = *op.children[1 - source];
		if (IsDependentJoin(op)) {
			// The subquery would run for more rows.
			return can_run_first && !HasOperator(other, [](const LogicalOperator &part) {
				       return HasSubquery(part) || CallsModel(part) || CanFailOnText(part);
			       });
		}
		// DuckDB can filter the first input with the join keys of the second.
		return can_run_first && !(source == 1 && PlanCallsModel(other));
	}

	//! Finds the columns that call a model or read the answer of a late column, and that no operator needs earlier.
	//! Conditions are late if they can wait and that saves calls.
	void FindLateCalls() {
		for (idx_t op_index = operators.size(); op_index-- > 0;) {
			auto &op = operators[op_index].get();
			if (IsFilter(op)) {
				// Conditions of one filter are sorted later, but DuckDB would move these below a correlated subquery.
				bool saves_calls = op_index > 0 || !optimized;
				for (auto &condition : op.expressions) {
					if (waiting_conditions.count(*condition) &&
					    (ReadsColumn(*condition, late_columns) || (saves_calls && CallsModel(*condition)))) {
						late_conditions.insert(*condition);
					}
				}
			}
			if (!IsProjection(op)) {
				continue;
			}
			auto &projection = op.Cast<LogicalProjection>();
			for (idx_t i = 0; i < projection.expressions.size(); i++) {
				ColumnBinding column(projection.table_index, ProjectionIndex(i));
				auto &expression = *projection.expressions[i];
				if ((CallsModel(expression) || ReadsColumn(expression, late_columns)) &&
				    !required_columns.count(column)) {
					late_columns.insert(column);
				}
			}
		}
	}

	//! Finds the columns that the new plan needs. It leaves out the columns that nothing reads: DuckDB turns a mark
	//! join into a semi join, for example, if no other operator has the mark.
	void FindOutput() {
		if (late_columns.empty() && late_conditions.empty()) {
			return;
		}
		column_binding_set_t used_columns;
		bool knows_used_columns = FindUsedColumns(parents, used_columns);
		plan->ResolveOperatorTypes();
		auto bindings = plan->GetColumnBindings();
		for (idx_t i = 0; i < bindings.size(); i++) {
			if (!knows_used_columns || used_columns.count(bindings[i])) {
				output.push_back({bindings[i], plan->types[i]});
			}
		}
	}

	//! Takes the late calls out of the operators, which hand on the inputs of these calls instead.
	void RemoveLateCalls() {
		for (idx_t op_index = operators.size(); op_index-- > 0;) {
			auto &op = operators[op_index].get();
			if (IsProjection(op)) {
				RebuildProjection(op.Cast<LogicalProjection>());
				continue;
			}
			if (IsFilter(op)) {
				RemoveLateConditions(op.expressions);
			}
			UpdateColumns(op);
			auto projection_map = LogicalOperatorVisitor::GetProjectionMap(op, GetSource(op).GetIndex());
			if (projection_map) {
				projection_map->clear();
			}
		}
	}

	void RebuildProjection(LogicalProjection &projection) {
		auto old_index = projection.table_index;
		projection.table_index = binder.GenerateTableIndex();
		vector<unique_ptr<Expression>> expressions;
		column_binding_map_t<ColumnBinding> new_columns;
		LateCalls removed;
		for (idx_t i = 0; i < projection.expressions.size(); i++) {
			ColumnBinding column(old_index, ProjectionIndex(i));
			auto &expression = projection.expressions[i];
			if (late_columns.count(column)) {
				removed.columns.push_back(column);
				RemoveExpression(removed, expression);
				continue;
			}
			UpdateColumns(expression);
			auto index = ColumnBinding::PushExpression(expressions, std::move(expression));
			new_columns.emplace(column, ColumnBinding(projection.table_index, index));
		}
		if (!removed.columns.empty()) {
			late.push_back(std::move(removed));
		}
		for (auto &input : inputs) {
			auto expression = input->Copy();
			UpdateColumns(expression);
			idx_t index = 0;
			while (index < expressions.size() && !expressions[index]->Equals(*expression)) {
				index++;
			}
			if (index == expressions.size()) {
				expressions.push_back(std::move(expression));
			}
			new_columns.emplace(input->Cast<BoundColumnRefExpression>().Binding(),
			                    ColumnBinding(projection.table_index, ProjectionIndex(index)));
		}
		if (expressions.empty()) {
			// The rows still need a column.
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
		projection.expressions = std::move(expressions);
		columns = std::move(new_columns);
	}

	void RemoveLateConditions(vector<unique_ptr<Expression>> &conditions) {
		LateCalls removed;
		vector<unique_ptr<Expression>> other_conditions;
		for (auto &condition : conditions) {
			if (late_conditions.count(*condition)) {
				RemoveExpression(removed, condition);
			} else {
				other_conditions.push_back(std::move(condition));
			}
		}
		conditions = std::move(other_conditions);
		if (!removed.expressions.empty()) {
			late.push_back(std::move(removed));
		}
	}

	//! Remembers a late column or condition and the columns that it reads.
	void RemoveExpression(LateCalls &removed, unique_ptr<Expression> &expression) {
		VisitColumns(*expression, [&](const BoundColumnRefExpression &input) {
			if (!late_columns.count(input.Binding())) {
				// The columns of the operator below the last projection and of windows keep their place.
				columns.emplace(input.Binding(), input.Binding());
				inputs.push_back(input.Copy());
			}
		});
		removed.expressions.push_back(std::move(expression));
	}

	//! Adds the late calls for the rows that are left, in the same order as before.
	void AddLateCalls() {
		for (auto &column : output) {
			if (!late_columns.count(column.binding)) {
				columns.emplace(column.binding, column.binding);
			}
		}
		// The columns of the last projection are a part of the output.
		LateCalls last_columns;
		if (!late.back().columns.empty()) {
			last_columns = std::move(late.back());
			late.pop_back();
		}
		for (auto &added : late) {
			if (added.columns.empty()) {
				AddConditions(added);
			} else {
				AddColumns(added);
			}
		}
		AddOutput(last_columns);
	}

	//! Computes late columns next to the columns that are still needed.
	void AddColumns(LateCalls &added) {
		for (auto &expression : added.expressions) {
			UpdateColumns(expression);
		}
		column_binding_set_t needed_columns;
		for (auto &entry : columns) {
			needed_columns.insert(entry.second);
		}
		auto table_index = binder.GenerateTableIndex();
		vector<unique_ptr<Expression>> expressions;
		column_binding_map_t<ColumnBinding> new_places;
		plan->ResolveOperatorTypes();
		auto bindings = plan->GetColumnBindings();
		for (idx_t i = 0; i < bindings.size(); i++) {
			if (needed_columns.count(bindings[i])) {
				auto index = ColumnBinding::PushExpression(
				    expressions, make_uniq<BoundColumnRefExpression>(plan->types[i], bindings[i]));
				new_places.emplace(bindings[i], ColumnBinding(table_index, index));
			}
		}
		for (auto &entry : columns) {
			entry.second = new_places.at(entry.second);
		}
		for (idx_t i = 0; i < added.columns.size(); i++) {
			auto index = ColumnBinding::PushExpression(expressions, std::move(added.expressions[i]));
			columns.emplace(added.columns[i], ColumnBinding(table_index, index));
		}
		if (expressions.empty()) {
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
		AddOperator(make_uniq<LogicalProjection>(table_index, std::move(expressions)));
	}

	void AddConditions(LateCalls &added) {
		if (!optimized && !IsProjection(*plan)) {
			// The optimizer keeps conditions that can fail above a projection.
			LateCalls no_columns;
			AddColumns(no_columns);
		}
		auto filter = make_uniq<LogicalFilter>();
		for (auto &condition : added.expressions) {
			UpdateColumns(condition);
			filter->expressions.push_back(std::move(condition));
		}
		AddOperator(std::move(filter));
	}

	//! Restores the columns that the operators above expect.
	void AddOutput(LateCalls &last_columns) {
		vector<unique_ptr<Expression>> expressions;
		for (auto &column : output) {
			auto entry = std::find(last_columns.columns.begin(), last_columns.columns.end(), column.binding);
			if (entry == last_columns.columns.end()) {
				expressions.push_back(make_uniq<BoundColumnRefExpression>(column.type, columns.at(column.binding)));
				continue;
			}
			auto &expression = last_columns.expressions[NumericCast<idx_t>(entry - last_columns.columns.begin())];
			UpdateColumns(expression);
			expressions.push_back(std::move(expression));
		}
		if (expressions.empty()) {
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
		auto table_index = binder.GenerateTableIndex();
		AddOperator(make_uniq<LogicalProjection>(table_index, std::move(expressions)));

		CorrelatedColumnBindingReplacer replacer;
		for (idx_t i = 0; i < output.size(); i++) {
			replacer.replacement_bindings.emplace_back(output[i].binding,
			                                           ColumnBinding(table_index, ProjectionIndex(i)));
		}
		replacer.stop_operator = *plan;
		replacer.VisitOperator(*root);
	}

	void AddOperator(unique_ptr<LogicalOperator> op) {
		if (plan->has_estimated_cardinality) {
			op->SetEstimatedCardinality(plan->estimated_cardinality);
		}
		op->children.push_back(std::move(plan));
		plan = std::move(op);
	}

	//! Lets the operator read its columns from their new places.
	void UpdateColumns(LogicalOperator &op) const {
		CorrelatedColumnBindingReplacer replacer;
		for (auto &entry : columns) {
			replacer.replacement_bindings.emplace_back(entry.first, entry.second);
		}
		replacer.BuildIndex();
		replacer.VisitOperatorBindings(op);
		if (IsDependentJoin(op)) {
			replacer.VisitOperator(*op.children[1]);
		}
	}

	void UpdateColumns(unique_ptr<Expression> &expression) const {
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &) {
			    auto entry = columns.find(column.Binding());
			    if (entry != columns.end()) {
				    column.BindingMutable() = entry->second;
			    }
		    });
	}

	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! The operators above the plan, from the root down.
	const vector<reference<LogicalOperator>> &parents;
	//! The operator that drops rows with everything below it.
	unique_ptr<LogicalOperator> &plan;
	//! Whether DuckDB's optimizer is done with the plan.
	bool optimized;

	vector<reference<LogicalOperator>> operators;
	//! Whether the plan has correlated subqueries that DuckDB did not flatten yet, and can run them and all other joins
	//! before the model conditions.
	bool can_skip_joins = false;
	vector<OutputColumn> output;
	column_binding_set_t model_columns;
	column_binding_set_t required_columns;
	column_binding_set_t late_columns;
	reference_set_t<const Expression> waiting_conditions;
	reference_set_t<const Expression> late_conditions;
	//! The late calls of each operator, from the lowest operator up.
	vector<LateCalls> late;
	//! The columns that the late calls read.
	vector<unique_ptr<Expression>> inputs;
	//! The new place of each old column.
	column_binding_map_t<ColumnBinding> columns;
};

void MoveModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, vector<reference<LogicalOperator>> &parents,
                    unique_ptr<LogicalOperator> &plan, bool optimized) {
	if (DropsRows(*plan)) {
		LateModelCalls(binder, root, parents, plan, optimized).Apply();
	}
	parents.push_back(*plan);
	for (auto &child : plan->children) {
		MoveModelCalls(binder, root, parents, child, optimized);
	}
	parents.pop_back();
}

void MoveModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, bool optimized) {
	vector<reference<LogicalOperator>> parents;
	MoveModelCalls(binder, root, parents, root, optimized);
}

//! Returns whether each model call in the expression reads one of the columns.
bool ModelCallsRead(const Expression &expression, const column_binding_set_t &columns) {
	bool all_read = !IsModelCall(expression) || ReadsColumn(expression, columns);
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { all_read = all_read && ModelCallsRead(child, columns); });
	return all_read;
}

//! Turns joins with a single row into filters if their conditions need a model, so that these conditions can wait too.
//! DuckDB makes such a join of WHERE ai_filter(body, (SELECT question FROM settings)).
void SplitJoins(unique_ptr<LogicalOperator> &plan, column_binding_set_t &model_columns) {
	for (auto &child : plan->children) {
		SplitJoins(child, model_columns);
	}
	if (IsProjection(*plan)) {
		AddModelColumns(*plan, model_columns);
	}
	if (!IsJoin(*plan)) {
		return;
	}
	auto &join = plan->Cast<LogicalJoin>();
	if (join.join_type != JoinType::INNER || !HasOneRow(*join.children[1])) {
		return;
	}
	auto bindings = join.children[0]->GetColumnBindings();
	column_binding_set_t source_columns(bindings.begin(), bindings.end());
	bool needs_model = false;
	bool calls_once = false;
	LogicalOperatorVisitor::EnumerateExpressions(*plan, [&](unique_ptr<Expression> *expression) {
		needs_model = needs_model || NeedsModel(**expression, model_columns);
		// A filter would repeat a call that only reads the single row.
		calls_once = calls_once || !ModelCallsRead(**expression, source_columns);
	});
	if (!needs_model || calls_once) {
		return;
	}
	auto filter = make_uniq<LogicalFilter>();
	if (plan->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
		filter->expressions.push_back(std::move(plan->Cast<LogicalAnyJoin>().condition));
		LogicalFilter::SplitPredicates(filter->expressions);
	} else {
		for (auto &condition : plan->Cast<LogicalComparisonJoin>().conditions) {
			filter->expressions.push_back(JoinCondition::CreateExpression(std::move(condition)));
		}
	}
	if (join.HasProjectionMap()) {
		// The filter leaves out the columns that the join left out.
		idx_t first_column = 0;
		for (idx_t i = 0; i < join.children.size(); i++) {
			auto column_count = join.children[i]->GetColumnBindings().size();
			auto &projection_map = *LogicalOperatorVisitor::GetProjectionMap(join, i);
			for (idx_t column = 0; column < (projection_map.empty() ? column_count : projection_map.size()); column++) {
				auto index = projection_map.empty() ? column : projection_map[column].GetIndex();
				filter->projection_map.emplace_back(first_column + index);
			}
			first_column += column_count;
		}
	}
	if (join.has_estimated_cardinality) {
		filter->SetEstimatedCardinality(join.estimated_cardinality);
	}
	filter->children.push_back(
	    make_uniq<LogicalCrossProduct>(std::move(join.children[0]), std::move(join.children[1])));
	plan = std::move(filter);
}

//! Checks the conditions that call a model last. DuckDB does not sort conditions that can fail, so
//! WHERE a % 10 = 0 AND ai_filter(...) would otherwise pay for every row.
void SortConditions(LogicalFilter &filter) {
	std::stable_partition(filter.expressions.begin(), filter.expressions.end(),
	                      [](const unique_ptr<Expression> &condition) { return !CallsModel(*condition); });
}

void SortConditions(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
		SortConditions(op.Cast<LogicalFilter>());
	}
	for (auto &child : op.children) {
		SortConditions(*child);
	}
}

//! Adds the IDs of the model calls in an expression.
void GetCallIds(const Expression &expression, vector<string> &ids) {
	optional_ptr<const FunctionData> bind_data;
	optional_ptr<const Expression> lambda;
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
		bind_data = expression.Cast<BoundAggregateExpression>().BindInfo().get();
	} else if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &call = expression.Cast<BoundFunctionExpression>();
		bind_data = call.BindInfo().get();
		lambda = GetLambda(call);
	}
	if (auto call_data = dynamic_cast<const ModelCallData *>(bind_data.get())) {
		ids.push_back(call_data->QueryId());
	}
	if (lambda) {
		GetCallIds(*lambda, ids);
	}
	ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) { GetCallIds(child, ids); });
}

//! Returns whether both are copies of one call that can give another result each time.
bool AreCopies(const Expression &left, const Expression &right) {
	if (!left.Equals(right)) {
		return false;
	}
	vector<string> left_ids;
	vector<string> right_ids;
	GetCallIds(left, left_ids);
	GetCallIds(right, right_ids);
	return left_ids == right_ids &&
	       (!left_ids.empty() || (left.HasQueryLocation() && left.GetQueryLocation() == right.GetQueryLocation()));
}

//! The model sees at least this many rows at once, so that several requests can run at the same time.
constexpr idx_t SMALLEST_BLOCK = 16;

//! Returns how many rows a LIMIT needs at first, or 0 if it cannot stop the query early.
idx_t GetFirstBlock(const LogicalLimit &limit) {
	idx_t rows = 0;
	for (auto value : {&limit.limit_val, &limit.offset_val}) {
		if (value->Type() == LimitNodeType::CONSTANT_VALUE) {
			rows += MinValue<idx_t>(value->GetConstantValue(), STANDARD_VECTOR_SIZE);
		}
	}
	bool needs_all_rows = limit.limit_val.Type() == LimitNodeType::CONSTANT_PERCENTAGE ||
	                      limit.limit_val.Type() == LimitNodeType::EXPRESSION_PERCENTAGE;
	return needs_all_rows || rows >= STANDARD_VECTOR_SIZE ? 0 : MaxValue(rows, SMALLEST_BLOCK);
}

//! Returns whether DuckDB passes the rows of an input on while it still reads this input.
bool StreamsInput(const LogicalOperator &op, idx_t child_index) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return child_index == 0;
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		// The second input is the query that reads the common table expression.
		return child_index == 1;
	case LogicalOperatorType::LOGICAL_UNION:
		return op.Cast<LogicalSetOperation>().setop_all;
	default:
		return false;
	}
}

using ColumnPlaces = column_binding_map_t<ColumnBinding>;

//! Lets the expression read its columns from their new places.
void UpdateColumns(unique_ptr<Expression> &expression, const ColumnPlaces &places) {
	ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
	    expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &) {
		    auto place = places.find(column.Binding());
		    if (place != places.end()) {
			    column.BindingMutable() = place->second;
		    }
	    });
}

void UpdateColumns(JoinCondition &condition, const ColumnPlaces &places) {
	if (condition.IsComparison()) {
		UpdateColumns(condition.LeftReference(), places);
		UpdateColumns(condition.RightReference(), places);
	} else {
		UpdateColumns(condition.JoinExpressionReference(), places);
	}
}

bool CallsModel(const JoinCondition &condition) {
	return condition.IsComparison() ? CallsModel(condition.GetLHS()) || CallsModel(condition.GetRHS())
	                                : CallsModel(condition.GetJoinExpression());
}

struct Column {
	ColumnBinding binding;
	LogicalType type;
};

vector<Column> GetColumns(LogicalOperator &op) {
	op.ResolveOperatorTypes();
	auto bindings = op.GetColumnBindings();
	vector<Column> columns;
	for (idx_t i = 0; i < bindings.size(); i++) {
		columns.push_back({bindings[i], op.types[i]});
	}
	return columns;
}

//! A first table with more rows than this is not kept to save a few calls for a much smaller second one.
constexpr idx_t MOST_SHARED_ROWS = 1000000;

//! Reads the first columns of a common table expression. Adds the places where the new operator has them.
unique_ptr<LogicalOperator> ReadTable(Binder &binder, TableIndex cte_index, const vector<Column> &columns,
                                      idx_t column_count, idx_t cardinality, ColumnPlaces &places) {
	auto table_index = binder.GenerateTableIndex();
	vector<LogicalType> types;
	vector<Identifier> names;
	for (idx_t i = 0; i < column_count; i++) {
		places[columns[i].binding] = ColumnBinding(table_index, ProjectionIndex(i));
		types.push_back(columns[i].type);
		names.emplace_back("column" + std::to_string(i));
	}
	auto reference = make_uniq<LogicalCTERef>(table_index, cte_index, std::move(types), std::move(names));
	reference->SetEstimatedCardinality(cardinality);
	return std::move(reference);
}

//! Returns whether a join returns the rows of a table that have no partner in the other one.
bool KeepsRows(JoinType join_type, idx_t side) {
	switch (join_type) {
	case JoinType::ANTI:
	case JoinType::LEFT:
	case JoinType::MARK:
	case JoinType::SINGLE:
		return side == 0;
	case JoinType::RIGHT:
	case JoinType::RIGHT_ANTI:
		return side == 1;
	default:
		return join_type == JoinType::OUTER;
	}
}

bool IsEquality(const JoinCondition &condition) {
	return condition.IsComparison() && (condition.GetComparisonType() == ExpressionType::COMPARE_EQUAL ||
	                                    condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
}

//! Returns whether a table has too many rows to keep it for the sake of a much smaller one.
bool IsMuchLarger(idx_t row_count, idx_t other_count) {
	return row_count > MOST_SHARED_ROWS && row_count / 100 > other_count;
}

//! Returns whether the first table of a join can be read before the second one. DuckDB keeps the second one in memory
//! anyway, but it reads the first one while it joins. It skips rows of the first one if a LIMIT has enough rows, if the
//! second one is empty or if their key is not in it. These rows must not need more calls, and they must not fail.
bool CanReadAhead(ClientContext &context, LogicalOperator &join, idx_t first_block) {
	auto &rows = *join.children[0];
	if (first_block == 0 && KeepsRows(join.Cast<LogicalJoin>().join_type, 0)) {
		return true;
	}
	bool costs_more = PlanCallsModel(rows) && (first_block > 0 || rows.EstimateCardinality(context) >
	                                                                  join.children[1]->EstimateCardinality(context));
	return !costs_more && !HasOperator(rows, [](const LogicalOperator &op) { return CanFail(op); });
}

//! Adds the parts of an AND as conditions of their own.
void SplitConditions(unique_ptr<Expression> expression, vector<JoinCondition> &conditions) {
	if (expression->GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		conditions.emplace_back(std::move(expression));
		return;
	}
	for (auto &part : expression->Cast<BoundConjunctionExpression>().GetChildrenMutable()) {
		SplitConditions(std::move(part), conditions);
	}
}

unique_ptr<LogicalJoin> JoinRows(ClientContext &context, JoinType type, unique_ptr<LogicalOperator> rows,
                                 unique_ptr<LogicalOperator> partners, vector<JoinCondition> conditions) {
	unique_ptr<LogicalJoin> join;
	if (std::any_of(conditions.begin(), conditions.end(),
	                [](const JoinCondition &condition) { return condition.IsComparison(); })) {
		auto comparison_join = make_uniq<LogicalComparisonJoin>(type);
		comparison_join->conditions = std::move(conditions);
		join = std::move(comparison_join);
	} else {
		auto any_join = make_uniq<LogicalAnyJoin>(type);
		any_join->condition = JoinCondition::CreateExpression(std::move(conditions));
		join = std::move(any_join);
	}
	join->SetEstimatedCardinality(rows->EstimateCardinality(context));
	join->children.push_back(std::move(rows));
	join->children.push_back(std::move(partners));
	return join;
}

//! Leaves out the rows that a join drops before the model sees them. DuckDB reads each table on its own first, so
//! FROM orders JOIN customers USING (customer_id) WHERE country = 'IT' AND ai_filter(note, '...') would pay for the
//! orders of all countries. A new join below the model call compares the rows with the other table, which is read once.
class DroppedRows {
public:
	DroppedRows(ClientContext &context_p, Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	            unique_ptr<LogicalOperator> &plan_p, reference_set_t<LogicalOperator> &callers_p,
	            reference_set_t<LogicalOperator> &new_joins_p, bool drops_marked_rows_p, idx_t first_block_p)
	    : context(context_p), binder(binder_p), root(root_p), plan(plan_p),
	      join_type(plan_p->Cast<LogicalJoin>().join_type), callers(callers_p), new_joins(new_joins_p),
	      drops_marked_rows(drops_marked_rows_p), first_block(first_block_p) {
	}

	//! Returns whether the join is now below a common table expression with one of its tables.
	bool Apply() {
		vector<idx_t> sides {0, 1};
		if (plan->children[1]->EstimateCardinality(context) > plan->children[0]->EstimateCardinality(context)) {
			std::swap(sides[0], sides[1]);
		}
		for (auto side : sides) {
			if (FindPlaces(side)) {
				AddJoins(side);
				return true;
			}
		}
		return false;
	}

private:
	//! A part of the plan whose rows can be left out, and the conditions with its columns on the left.
	struct Place {
		reference<unique_ptr<LogicalOperator>> rows;
		vector<JoinCondition> conditions;
	};

	//! Finds the places below one of the tables where a new join saves calls.
	bool FindPlaces(idx_t side) {
		auto &rows = plan->children[side];
		auto &other = *plan->children[1 - side];
		if (!callers.count(*rows) || !FindNewType(side) ||
		    IsMuchLarger(other.EstimateCardinality(context), rows->EstimateCardinality(context)) ||
		    (side == 1 && !CanReadAhead(context, *plan, first_block))) {
			return false;
		}
		other_columns = GetColumns(other);
		other_bindings.clear();
		for (auto &column : other_columns) {
			other_bindings.insert(column.binding);
		}
		FindPlaces(rows, GetConditions(side), false);
		return !places.empty();
	}

	//! Finds the type of a join that leaves out rows of this table without a change of the result.
	bool FindNewType(idx_t side) {
		if (!KeepsRows(join_type, side)) {
			// A NULL in the subquery of NOT IN changes the result, so a mark must tell these rows apart.
			new_type = join_type == JoinType::MARK ? JoinType::MARK : JoinType::SEMI;
			return true;
		}
		// The rows with a partner are not needed.
		new_type = JoinType::ANTI;
		return join_type == JoinType::ANTI || join_type == JoinType::RIGHT_ANTI ||
		       (join_type == JoinType::MARK && drops_marked_rows);
	}

	//! Returns the conditions of the join that can be checked early, with the columns of this table on the left.
	vector<JoinCondition> GetConditions(idx_t side) {
		vector<JoinCondition> conditions;
		if (plan->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			SplitConditions(plan->Cast<LogicalAnyJoin>().condition->Copy(), conditions);
		} else {
			for (auto &condition : plan->Cast<LogicalComparisonJoin>().conditions) {
				if (!condition.IsComparison()) {
					SplitConditions(condition.GetJoinExpression().Copy(), conditions);
					continue;
				}
				conditions.push_back(condition.Copy());
				if (side == 1) {
					conditions.back().Swap();
				}
			}
		}
		return KeepConditions(std::move(conditions), [&](JoinCondition &condition) {
			if (!condition.IsComparison()) {
				auto &expression = condition.GetJoinExpression();
				return new_type != JoinType::MARK && !expression.IsVolatile() && !CanFail(expression);
			}
			// DuckDB computes no keys of the first table if the second one is empty.
			return !condition.GetLHS().IsVolatile() && !condition.GetRHS().IsVolatile() &&
			       !(side == 1 && CanFail(condition.GetRHS()));
		});
	}

	//! Leaves out some conditions. A row without a partner under the others can still be left out, but a row with a
	//! partner cannot.
	vector<JoinCondition> KeepConditions(vector<JoinCondition> conditions,
	                                     const std::function<bool(JoinCondition &)> &check) const {
		vector<JoinCondition> kept;
		for (auto &condition : conditions) {
			if (check(condition)) {
				kept.push_back(std::move(condition));
			} else if (new_type == JoinType::ANTI) {
				return vector<JoinCondition>();
			}
		}
		if (std::none_of(kept.begin(), kept.end(),
		                 [&](const JoinCondition &condition) { return ReadsRows(condition); })) {
			return vector<JoinCondition>();
		}
		return kept;
	}

	//! Returns whether the condition reads more than the other table.
	bool ReadsRows(const JoinCondition &condition) const {
		if (condition.IsComparison()) {
			return true;
		}
		bool reads_rows = false;
		VisitColumns(condition.GetJoinExpression(), [&](const BoundColumnRefExpression &column) {
			reads_rows = reads_rows || !other_bindings.count(column.Binding());
		});
		return reads_rows;
	}

	//! Finds the lowest places where these conditions can leave out rows before a model call. Returns whether all rows
	//! of the operator pass such a place with all of the conditions.
	bool FindPlaces(unique_ptr<LogicalOperator> &rows, vector<JoinCondition> conditions, bool is_called) {
		if (conditions.empty()) {
			return false;
		}
		idx_t count = 0;
		auto inputs = callers.count(*rows) ? GetInputs(*rows) : vector<idx_t>();
		for (auto index : inputs) {
			auto input_conditions = MoveConditions(*rows, index, conditions);
			bool has_all_conditions = input_conditions.size() == conditions.size();
			if (FindPlaces(rows->children[index], std::move(input_conditions), CallsModel(*rows)) &&
			    has_all_conditions) {
				count++;
			}
		}
		if (count > 0 && (rows->type != LogicalOperatorType::LOGICAL_UNION || count == inputs.size())) {
			return true;
		}
		if (is_called) {
			places.push_back({rows, std::move(conditions)});
		}
		return is_called;
	}

	//! Returns the inputs of an operator whose rows can be left out before the operator reads them.
	static vector<idx_t> GetInputs(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
			if (op.Cast<LogicalAggregate>().groups.empty()) {
				return {};
			}
			return {0};
		case LogicalOperatorType::LOGICAL_DISTINCT:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_UNNEST:
		case LogicalOperatorType::LOGICAL_WINDOW:
			return {0};
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			return {1};
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
			return {0, 1};
		case LogicalOperatorType::LOGICAL_UNION: {
			vector<idx_t> inputs;
			for (idx_t i = 0; i < op.children.size(); i++) {
				inputs.push_back(i);
			}
			return inputs;
		}
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
			break;
		default:
			return {};
		}
		// An ASOF join picks the closest row of the second table.
		bool is_asof = op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN;
		switch (op.Cast<LogicalJoin>().join_type) {
		case JoinType::INNER:
			return is_asof ? vector<idx_t> {0} : vector<idx_t> {0, 1};
		case JoinType::ANTI:
		case JoinType::LEFT:
		case JoinType::MARK:
		case JoinType::SEMI:
		case JoinType::SINGLE:
			return {0};
		case JoinType::RIGHT:
		case JoinType::RIGHT_ANTI:
		case JoinType::RIGHT_SEMI:
			return is_asof ? vector<idx_t>() : vector<idx_t> {1};
		default:
			return {};
		}
	}

	//! Returns the conditions with the columns of an input instead of those of the operator.
	vector<JoinCondition> MoveConditions(LogicalOperator &op, idx_t input, const vector<JoinCondition> &conditions) {
		vector<JoinCondition> copies;
		for (auto &condition : conditions) {
			copies.push_back(condition.Copy());
		}
		bool drops_rows = CanDropRows(op);
		return KeepConditions(std::move(copies), [&](JoinCondition &condition) {
			auto &expression =
			    condition.IsComparison() ? condition.LeftReference() : condition.JoinExpressionReference();
			// The operator can leave out the rows that the condition fails on.
			bool can_move = !drops_rows || !CanFail(*expression);
			ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
			    expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &child) {
				    if (!can_move || other_bindings.count(column.Binding())) {
					    return;
				    }
				    auto input_column = GetInputColumn(op, input, column);
				    can_move = input_column != nullptr;
				    if (can_move) {
					    child = std::move(input_column);
				    }
			    });
			return can_move;
		});
	}

	static bool CanDropRows(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		case LogicalOperatorType::LOGICAL_DISTINCT:
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_WINDOW:
			return false;
		case LogicalOperatorType::LOGICAL_FILTER:
			return !op.expressions.empty();
		default:
			return true;
		}
	}

	//! Returns what a column of the operator is in its input, or nullptr if the operator needs the rows of the input
	//! that have another value in it.
	static unique_ptr<Expression> GetInputColumn(LogicalOperator &op, idx_t input,
	                                             const BoundColumnRefExpression &column) {
		auto binding = column.Binding();
		auto index = binding.column_index.GetIndex();
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
			return CopyIfStable(*op.expressions[index]);
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggregate = op.Cast<LogicalAggregate>();
			if (binding.table_index != aggregate.group_index || aggregate.grouping_sets.size() > 1) {
				return nullptr;
			}
			return CopyIfStable(*aggregate.groups[index]);
		}
		case LogicalOperatorType::LOGICAL_UNION:
			return make_uniq<BoundColumnRefExpression>(column.GetReturnType(),
			                                           op.children[input]->GetColumnBindings()[index]);
		case LogicalOperatorType::LOGICAL_DISTINCT:
			if (!HasColumn(op.Cast<LogicalDistinct>().distinct_targets, binding)) {
				return nullptr;
			}
			break;
		case LogicalOperatorType::LOGICAL_WINDOW:
			if (!std::all_of(op.expressions.begin(), op.expressions.end(), [&](const unique_ptr<Expression> &window) {
				    return HasColumn(window->Cast<BoundWindowExpression>().Partitions(), binding);
			    })) {
				return nullptr;
			}
			break;
		default:
			break;
		}
		auto bindings = op.children[input]->GetColumnBindings();
		bool is_input = std::find(bindings.begin(), bindings.end(), binding) != bindings.end();
		return is_input ? column.Copy() : nullptr;
	}

	static unique_ptr<Expression> CopyIfStable(const Expression &expression) {
		return expression.IsVolatile() ? nullptr : expression.Copy();
	}

	static bool HasColumn(const vector<unique_ptr<Expression>> &expressions, const ColumnBinding &binding) {
		return std::any_of(expressions.begin(), expressions.end(), [&](const unique_ptr<Expression> &expression) {
			return expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
			       expression->Cast<BoundColumnRefExpression>().Binding() == binding;
		});
	}

	//! Lets the join and the new joins read the other table from a common table expression.
	void AddJoins(idx_t side) {
		auto &other = plan->children[1 - side];
		other_count = other->EstimateCardinality(context);
		table_index = binder.GenerateTableIndex();
		auto table = std::move(other);
		ColumnPlaces new_columns;
		other = ReadTable(binder, table_index, other_columns, other_columns.size(), other_count, new_columns);
		CorrelatedColumnBindingReplacer replacer;
		for (auto &column : new_columns) {
			replacer.replacement_bindings.emplace_back(column.first, column.second);
		}
		replacer.BuildIndex();
		replacer.VisitOperator(*root);
		for (auto &place : places) {
			AddJoin(place);
		}
		auto cardinality = plan->EstimateCardinality(context);
		plan = make_uniq<LogicalMaterializedCTE>("ai_join_rows", table_index, other_columns.size(), std::move(table),
		                                         std::move(plan), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		plan->SetEstimatedCardinality(cardinality);
		callers.insert(*plan);
	}

	void AddJoin(Place &place) {
		auto &rows = place.rows.get();
		ColumnPlaces new_columns;
		auto partners = ReadTable(binder, table_index, other_columns, other_columns.size(), other_count, new_columns);
		for (auto &condition : place.conditions) {
			UpdateColumns(condition, new_columns);
		}
		std::stable_partition(place.conditions.begin(), place.conditions.end(),
		                      [](const JoinCondition &condition) { return condition.IsComparison(); });
		bool calls_model = callers.count(*rows) > 0;
		auto columns = GetColumns(*rows);
		auto join = JoinRows(context, new_type, std::move(rows), std::move(partners), std::move(place.conditions));
		new_joins.insert(*join);
		if (calls_model) {
			callers.insert(*join);
		}
		if (new_type != JoinType::MARK) {
			rows = std::move(join);
			return;
		}
		join->mark_index = binder.GenerateTableIndex();
		auto filter = make_uniq<LogicalFilter>(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_DISTINCT_FROM,
		    make_uniq<BoundColumnRefExpression>(LogicalType::BOOLEAN,
		                                        ColumnBinding(join->mark_index, ProjectionIndex(0))),
		    make_uniq<BoundConstantExpression>(Value::BOOLEAN(false))));
		for (idx_t i = 0; i < columns.size(); i++) {
			filter->projection_map.push_back(ProjectionIndex(i));
		}
		filter->SetEstimatedCardinality(join->EstimateCardinality(context));
		filter->children.push_back(std::move(join));
		if (calls_model) {
			callers.insert(*filter);
		}
		rows = std::move(filter);
	}

	ClientContext &context;
	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! The join.
	unique_ptr<LogicalOperator> &plan;
	JoinType join_type;
	//! The operators that have a model call at or below them.
	reference_set_t<LogicalOperator> &callers;
	//! The joins that this step added.
	reference_set_t<LogicalOperator> &new_joins;
	//! Whether the query drops the rows that a mark join marks, as NOT IN does.
	bool drops_marked_rows;
	//! The number of rows that a LIMIT above the join needs at first, or 0.
	idx_t first_block;

	JoinType new_type = JoinType::SEMI;
	vector<Place> places;
	//! The columns of the table that the new joins read.
	vector<Column> other_columns;
	column_binding_set_t other_bindings;
	idx_t other_count = 0;
	//! The common table expression with this table.
	TableIndex table_index;
};

//! Calls the model once for each row of a table if a join condition reads only that table. DuckDB checks the condition
//! for each pair of rows: FROM tickets t JOIN buckets b ON ai_score(t.body, 'urgency') BETWEEN b.low AND b.high would
//! pay for each ticket once per bucket, and the scores can differ. Rows that have no partner under the other conditions
//! need no call.
class JoinModelCalls {
public:
	JoinModelCalls(ClientContext &context_p, Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	               unique_ptr<LogicalOperator> &plan_p, bool can_share_rows_p, bool is_recursive_p, idx_t first_block_p)
	    : context(context_p), binder(binder_p), root(root_p), plan(plan_p),
	      join_type(plan_p->Cast<LogicalJoin>().join_type), can_share_rows(can_share_rows_p),
	      is_recursive(is_recursive_p), first_block(first_block_p) {
	}

	void Apply() {
		auto output = GetColumns(*plan);
		FindInputs();
		TakeConditions();
		SortConditions();
		bool is_changed = false;
		while (MoveNextCalls()) {
			SortConditions();
			is_changed = true;
		}
		ReturnConditions();
		if (is_changed) {
			AddOutput(output);
		}
	}

private:
	//! One of the two tables that are joined.
	struct Input {
		//! The columns of the table, and then the ones that were added.
		vector<Column> columns;
		//! Where the new plan has these columns.
		ColumnPlaces places;
		//! The index of the added columns until they have a place.
		TableIndex new_index;
		//! Whether the join returns the rows that have no partner.
		bool keeps_rows = false;
		//! Columns that are true for the rows that have a partner.
		vector<ColumnBinding> marks;
		//! Whether these rows pass all of the first conditions with a partner.
		bool has_exact_partners = false;
		//! The common table expression with the rows of the table, and how many of the columns it has.
		TableIndex rows_index;
		idx_t shared_column_count = 0;
		//! The position of the column with the numbers of the rows.
		optional_idx number_index;
	};

	//! The rows of a table that get an answer before the join.
	enum class CalledRows : uint8_t { NONE, ALL, WITH_PARTNER };

	using CallVisitor = std::function<void(unique_ptr<Expression> &call, bool is_condition)>;

	void FindInputs() {
		for (idx_t side = 0; side < 2; side++) {
			Input input;
			input.new_index = binder.GenerateTableIndex();
			input.columns = GetColumns(*plan->children[side]);
			for (auto &column : input.columns) {
				input.places.emplace(column.binding, column.binding);
			}
			input.keeps_rows = KeepsRows(join_type, side);
			inputs.push_back(std::move(input));
		}
	}

	//! Takes the conditions out of the join, with each part of an AND as a condition of its own.
	void TakeConditions() {
		if (plan->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			SplitConditions(std::move(plan->Cast<LogicalAnyJoin>().condition), conditions);
			return;
		}
		for (auto &condition : plan->Cast<LogicalComparisonJoin>().conditions) {
			were_comparisons.push_back(condition.IsComparison());
			if (condition.IsComparison()) {
				conditions.push_back(std::move(condition));
			} else {
				SplitConditions(std::move(condition.JoinExpressionReference()), conditions);
			}
		}
	}

	//! Puts the conditions back. The join can refer to a comparison by its position.
	void ReturnConditions() {
		vector<JoinCondition> comparisons;
		vector<JoinCondition> others;
		for (auto &condition : conditions) {
			for (auto &input : inputs) {
				UpdateColumns(condition, input.places);
			}
			(condition.IsComparison() ? comparisons : others).push_back(std::move(condition));
		}
		if (plan->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			plan->Cast<LogicalAnyJoin>().condition = JoinCondition::CreateExpression(std::move(others));
			return;
		}
		idx_t comparison_count = 0;
		vector<JoinCondition> join_conditions;
		for (auto was_comparison : were_comparisons) {
			if (was_comparison) {
				join_conditions.push_back(std::move(comparisons[comparison_count++]));
			} else {
				join_conditions.emplace_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
			}
		}
		if (!others.empty()) {
			auto place = std::find(were_comparisons.begin(), were_comparisons.end(), false) - were_comparisons.begin();
			join_conditions[NumericCast<idx_t>(place)] =
			    JoinCondition(JoinCondition::CreateExpression(std::move(others)));
		}
		plan->Cast<LogicalComparisonJoin>().conditions = std::move(join_conditions);
	}

	//! Puts the conditions that call a model last. DuckDB checks comparisons of the two tables before all others. A
	//! condition that can fail stays behind a model condition, which may rule out the text that it fails on.
	void SortConditions() {
		vector<idx_t> positions;
		vector<JoinCondition> first;
		vector<JoinCondition> last;
		for (idx_t i = 0; i < conditions.size(); i++) {
			if (conditions[i].IsComparison()) {
				continue;
			}
			bool is_last =
			    CallsModel(conditions[i]) || (!last.empty() && CanFailOnText(conditions[i].GetJoinExpression()));
			(is_last ? last : first).push_back(std::move(conditions[i]));
			positions.push_back(i);
		}
		std::move(last.begin(), last.end(), std::back_inserter(first));
		for (idx_t i = 0; i < positions.size(); i++) {
			conditions[positions[i]] = std::move(first[i]);
		}
	}

	//! Moves the calls of one condition out of the join. This condition can then rule out rows for the next one.
	bool MoveNextCalls() {
		for (bool is_comparison : {true, false}) {
			for (auto &condition : conditions) {
				if (condition.IsComparison() == is_comparison && MoveCalls(condition)) {
					return true;
				}
			}
		}
		return false;
	}

	bool MoveCalls(const JoinCondition &condition) {
		FindCurrentConditions(condition);
		FindFirstConditions();
		if (IsHashKey(condition) && current_conditions.size() == 1 && first_conditions.empty() &&
		    (join_type == JoinType::MARK || !HasOtherCalls())) {
			return false;
		}
		vector<CalledRows> called_rows;
		for (idx_t side = 0; side < inputs.size(); side++) {
			called_rows.push_back(FindCalledRows(side));
		}
		for (idx_t side = 0; side < inputs.size(); side++) {
			if (called_rows[side] == CalledRows::WITH_PARTNER) {
				ShareRows(1 - side);
			}
		}
		bool has_calls = false;
		for (idx_t side = 0; side < inputs.size(); side++) {
			if (called_rows[side] == CalledRows::WITH_PARTNER) {
				FindPartners(side);
			}
			if (called_rows[side] != CalledRows::NONE) {
				AddAnswers(side);
				has_calls = true;
			}
		}
		return has_calls;
	}

	//! Finds the conditions that have a copy of a call of this one. The copies share one answer.
	void FindCurrentConditions(const JoinCondition &condition) {
		current_conditions.clear();
		calls_in_comparison = false;
		auto ids = GetCallIds(condition);
		for (auto &other : conditions) {
			if (RefersToSameObject(condition, other) || HaveCommonId(ids, GetCallIds(other))) {
				current_conditions.push_back(other);
				calls_in_comparison = calls_in_comparison || other.IsComparison();
			}
		}
	}

	static bool HaveCommonId(const vector<string> &left, const vector<string> &right) {
		return std::find_first_of(left.begin(), left.end(), right.begin(), right.end()) != left.end();
	}

	static vector<string> GetCallIds(const JoinCondition &condition) {
		vector<string> ids;
		if (condition.IsComparison()) {
			duckdb_ai::GetCallIds(condition.GetLHS(), ids);
			duckdb_ai::GetCallIds(condition.GetRHS(), ids);
		} else {
			duckdb_ai::GetCallIds(condition.GetJoinExpression(), ids);
		}
		return ids;
	}

	//! Finds the conditions that DuckDB can check before it calls a model.
	void FindFirstConditions() {
		first_conditions.clear();
		if (join_type == JoinType::MARK) {
			// A NULL in a key changes the result of IN.
			return;
		}
		bool is_first = true;
		for (auto &condition : conditions) {
			if (condition.IsComparison()) {
				if (!condition.GetLHS().IsVolatile() && !condition.GetRHS().IsVolatile()) {
					first_conditions.push_back(condition.Copy());
				}
				continue;
			}
			auto &expression = condition.GetJoinExpression();
			is_first = is_first && !CallsModel(expression);
			// DuckDB checks the comparisons first, so they can rule out the values that another condition fails on.
			if (is_first && !expression.IsVolatile() && !(calls_in_comparison && CanFail(expression))) {
				first_conditions.push_back(condition.Copy());
			}
		}
		std::stable_partition(first_conditions.begin(), first_conditions.end(),
		                      [](const JoinCondition &condition) { return condition.IsComparison(); });
	}

	//! Returns whether DuckDB computes both sides of the comparison once per row.
	bool IsHashKey(const JoinCondition &condition) const {
		return condition.IsComparison() && plan->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		       std::any_of(conditions.begin(), conditions.end(), IsEquality);
	}

	//! Returns whether another condition has calls that can move.
	bool HasOtherCalls() {
		return std::any_of(conditions.begin(), conditions.end(), [&](JoinCondition &condition) {
			return !RefersToSameObject(condition, current_conditions[0].get()) &&
			       (HasCalls(condition, 0) || HasCalls(condition, 1));
		});
	}

	bool HasCalls(JoinCondition &condition, idx_t side) {
		return VisitCalls(condition, side, [](unique_ptr<Expression> &, bool) {});
	}

	CalledRows FindCalledRows(idx_t side) {
		if (std::none_of(current_conditions.begin(), current_conditions.end(),
		                 [&](JoinCondition &condition) { return HasCalls(condition, side); })) {
			return CalledRows::NONE;
		}
		auto row_count = plan->children[side]->EstimateCardinality(context);
		auto other_count = plan->children[1 - side]->EstimateCardinality(context);
		bool can_find_partners = can_share_rows && !is_recursive;
		if (side == 1) {
			if (first_block > 0 && !calls_in_comparison && row_count > first_block &&
			    std::any_of(first_conditions.begin(), first_conditions.end(), IsEquality)) {
				return CalledRows::NONE;
			}
			if (IsMuchLarger(other_count, row_count)) {
				return CalledRows::ALL;
			}
			// DuckDB computes no keys of the first table if the second one is empty.
			bool keys_can_fail =
			    std::any_of(first_conditions.begin(), first_conditions.end(), [](const JoinCondition &condition) {
				    return condition.IsComparison() && CanFail(condition.GetLHS());
			    });
			can_find_partners = can_find_partners && !keys_can_fail && CanReadAhead(context, *plan, first_block);
		}
		if (can_find_partners) {
			return CalledRows::WITH_PARTNER;
		}
		if (calls_in_comparison || first_conditions.empty()) {
			return CalledRows::ALL;
		}
		// A row of the smaller table tends to have several partners, and a row of the larger one at most one.
		return row_count <= other_count && first_block == 0 && !is_recursive ? CalledRows::ALL : CalledRows::NONE;
	}

	//! Returns whether the expression reads columns of this table and of no other.
	bool ReadsOnly(const Expression &expression, idx_t side) const {
		bool reads_table = false;
		bool reads_other = false;
		VisitColumns(expression, [&](const BoundColumnRefExpression &column) {
			auto is_own = inputs[side].places.count(column.Binding()) > 0;
			reads_table = reads_table || is_own;
			reads_other = reads_other || !is_own;
		});
		return reads_table && !reads_other;
	}

	//! Returns whether the condition is about this table alone.
	bool ReadsOnly(const JoinCondition &condition, idx_t side) const {
		return !condition.IsComparison() && ReadsOnly(condition.GetJoinExpression(), side);
	}

	bool VisitCalls(JoinCondition &condition, idx_t side, const CallVisitor &visitor) {
		if (condition.IsComparison()) {
			return VisitCalls(side == 0 ? condition.LeftReference() : condition.RightReference(), side, false, visitor);
		}
		return VisitCalls(condition.JoinExpressionReference(), side, true, visitor);
	}

	//! Visits the largest parts of an expression that call a model and read only this table. AND and OR stop at the
	//! part that decides if the expression is a condition. Returns whether there is such a part.
	bool VisitCalls(unique_ptr<Expression> &expression, idx_t side, bool is_condition, const CallVisitor &visitor) {
		if (!CallsModel(*expression)) {
			return false;
		}
		if (ReadsOnly(*expression, side) && !CanFailOnAnswer(*expression)) {
			visitor(expression, is_condition);
			return true;
		}
		if (IsLazy(*expression)) {
			// The other table can decide that a row needs no call.
			return false;
		}
		bool has_calls = false;
		if (expression->GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION || !is_condition) {
			ExpressionIterator::EnumerateChildren(*expression, [&](unique_ptr<Expression> &child) {
				has_calls = VisitCalls(child, side, false, visitor) || has_calls;
			});
			return has_calls;
		}
		auto is_and = expression->GetExpressionType() == ExpressionType::CONJUNCTION_AND;
		auto guard_count = guards.size();
		vector<string> visited_ids;
		for (auto &child : expression->Cast<BoundConjunctionExpression>().GetChildrenMutable()) {
			if (child->IsVolatile()) {
				vector<string> ids;
				duckdb_ai::GetCallIds(*child, ids);
				if (has_calls && !HaveCommonId(ids, visited_ids)) {
					// The answer of an earlier part can decide that a row needs no call for this one.
					continue;
				}
				if (VisitCalls(child, side, true, visitor)) {
					visited_ids.insert(visited_ids.end(), ids.begin(), ids.end());
					has_calls = true;
				}
			} else if (ReadsOnly(*child, side)) {
				guards.push_back(is_and ? child->Copy() : IsNotTrue(*child));
			} else if (is_and) {
				// The pairs that pass this part can be fewer than the rows of the table.
				break;
			}
		}
		guards.erase(guards.begin() + NumericCast<int64_t>(guard_count), guards.end());
		return has_calls;
	}

	static bool IsLazy(const Expression &expression) {
		return expression.GetExpressionClass() == ExpressionClass::BOUND_CASE ||
		       expression.GetExpressionType() == ExpressionType::OPERATOR_COALESCE;
	}

	//! Returns whether an expression can fail on the answer of a model, as ai_complete(body)::INTEGER does. The join
	//! keeps that part, because it can skip an answer that no pair of rows needs.
	static bool CanFailOnAnswer(const Expression &expression) {
		if (IsModelCall(expression) || IsLazy(expression) || !CallsModel(expression)) {
			return false;
		}
		bool can_fail = expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
		                CanFail(expression.Cast<BoundFunctionExpression>());
		ExpressionIterator::EnumerateChildren(
		    expression, [&](const Expression &child) { can_fail = can_fail || CanFailOnAnswer(child); });
		return can_fail;
	}

	static unique_ptr<Expression> IsNotTrue(const Expression &condition) {
		return make_uniq<BoundCaseExpression>(condition.Copy(),
		                                      make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)),
		                                      make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	}

	//! Lets several operators read the rows of a table.
	void ShareRows(idx_t side) {
		auto &input = inputs[side];
		bool has_columns = input.shared_column_count > 0 &&
		                   (!input.number_index.IsValid() || input.number_index.GetIndex() < input.shared_column_count);
		for (idx_t i = input.shared_column_count; i < input.columns.size() && has_columns; i++) {
			column_binding_set_t column {input.columns[i].binding};
			has_columns =
			    std::none_of(first_conditions.begin(), first_conditions.end(), [&](const JoinCondition &condition) {
				    return condition.IsComparison()
				               ? ReadsColumn(condition.GetLHS(), column) || ReadsColumn(condition.GetRHS(), column)
				               : ReadsColumn(condition.GetJoinExpression(), column);
			    });
		}
		if (has_columns) {
			return;
		}
		input.rows_index = binder.GenerateTableIndex();
		input.shared_column_count = input.columns.size();
		auto &rows = plan->children[side];
		auto cardinality = rows->EstimateCardinality(context);
		shared_rows.emplace_back(input.rows_index, std::move(rows));
		rows = ReadRows(side, cardinality, input.places);
	}

	unique_ptr<LogicalOperator> ReadRows(idx_t side, idx_t cardinality, ColumnPlaces &places) {
		auto &input = inputs[side];
		return ReadTable(binder, input.rows_index, input.columns, input.shared_column_count, cardinality, places);
	}

	//! Leaves out the rows of a table that have no partner under the first conditions. If the join returns these rows,
	//! a new column marks the others.
	void FindPartners(idx_t side) {
		auto &input = inputs[side];
		vector<reference<const JoinCondition>> pair_conditions;
		vector<reference<const JoinCondition>> partner_conditions;
		input.has_exact_partners = true;
		for (auto &condition : first_conditions) {
			if (ReadsOnly(condition, side)) {
				continue;
			}
			if (!ReadsOnly(condition, 1 - side)) {
				pair_conditions.push_back(condition);
			} else if (CanFail(condition.GetJoinExpression())) {
				// The join may not check it for all of these rows.
				input.has_exact_partners = false;
			} else {
				partner_conditions.push_back(condition);
			}
		}
		bool finds_numbers = false;
		if (input.keeps_rows && !CanMarkRows(pair_conditions)) {
			finds_numbers = CanNumberRows(side);
			if (finds_numbers) {
				NumberRows(side);
			} else {
				KeepMarkConditions(pair_conditions);
				input.has_exact_partners = false;
			}
		}

		auto &rows = plan->children[side];
		auto places = input.places;
		auto partners = ReadRows(1 - side, plan->children[1 - side]->EstimateCardinality(context), places);
		unique_ptr<LogicalOperator> numbered_rows;
		if (finds_numbers) {
			numbered_rows = ReadRows(side, rows->EstimateCardinality(context), places);
		}
		if (!partner_conditions.empty()) {
			auto filter = make_uniq<LogicalFilter>();
			for (auto &condition : partner_conditions) {
				filter->expressions.push_back(condition.get().GetJoinExpression().Copy());
				UpdateColumns(filter->expressions.back(), places);
			}
			filter->SetEstimatedCardinality(partners->EstimateCardinality(context));
			filter->children.push_back(std::move(partners));
			partners = std::move(filter);
		}
		vector<JoinCondition> partner_join;
		for (auto &condition : pair_conditions) {
			partner_join.push_back(condition.get().Copy());
			UpdateColumns(partner_join.back(), places);
			if (side == 1 && partner_join.back().IsComparison()) {
				partner_join.back().Swap();
			}
		}
		if (partner_join.empty()) {
			// Any row is a partner.
			auto limit = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(1), BoundLimitNode());
			limit->SetEstimatedCardinality(1);
			limit->children.push_back(std::move(partners));
			partners = std::move(limit);
			partner_join.emplace_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)),
			                          make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)),
			                          ExpressionType::COMPARE_EQUAL);
		}
		if (!input.keeps_rows) {
			rows = JoinRows(context, JoinType::SEMI, std::move(rows), std::move(partners), std::move(partner_join));
			return;
		}
		unique_ptr<LogicalJoin> join;
		if (finds_numbers) {
			auto &number = input.columns[input.number_index.GetIndex()];
			vector<JoinCondition> same_number;
			same_number.emplace_back(make_uniq<BoundColumnRefExpression>(number.type, input.places[number.binding]),
			                         make_uniq<BoundColumnRefExpression>(number.type, places[number.binding]),
			                         ExpressionType::COMPARE_EQUAL);
			join = JoinRows(context, JoinType::MARK, std::move(rows),
			                JoinRows(context, JoinType::SEMI, std::move(numbered_rows), std::move(partners),
			                         std::move(partner_join)),
			                std::move(same_number));
		} else {
			join = JoinRows(context, JoinType::MARK, std::move(rows), std::move(partners), std::move(partner_join));
		}
		join->mark_index = binder.GenerateTableIndex();
		auto mark = AddColumn(input, LogicalType::BOOLEAN);
		input.places[mark] = ColumnBinding(join->mark_index, ProjectionIndex(0));
		input.marks.push_back(mark);
		rows = std::move(join);
	}

	//! Returns whether DuckDB can mark rows by these conditions: several equalities or one other comparison.
	static bool CanMarkRows(const vector<reference<const JoinCondition>> &pair_conditions) {
		auto equality_count = std::count_if(pair_conditions.begin(), pair_conditions.end(), IsEquality);
		return equality_count == NumericCast<int64_t>(pair_conditions.size()) ||
		       (pair_conditions.size() == 1 && pair_conditions[0].get().IsComparison());
	}

	//! Keeps some of the conditions, so that DuckDB can mark rows by them.
	static void KeepMarkConditions(vector<reference<const JoinCondition>> &pair_conditions) {
		vector<reference<const JoinCondition>> equalities;
		vector<reference<const JoinCondition>> comparisons;
		for (auto &condition : pair_conditions) {
			if (condition.get().IsComparison()) {
				(IsEquality(condition) ? equalities : comparisons).push_back(condition);
			}
		}
		if (equalities.empty() && !comparisons.empty()) {
			equalities.push_back(comparisons[0]);
		}
		pair_conditions = std::move(equalities);
	}

	//! Returns whether DuckDB can keep the rows of a table that has no more rows than a query can wait for.
	bool CanNumberRows(idx_t side) {
		auto &rows = *plan->children[side];
		return rows.EstimateCardinality(context) <= MOST_SHARED_ROWS &&
		       !(first_block > 0 && side == 0 && PlanCallsModel(rows));
	}

	//! Numbers the rows of a table, so that two operators can refer to the same row.
	void NumberRows(idx_t side) {
		auto &input = inputs[side];
		if (!input.number_index.IsValid()) {
			auto row_number = GetBuiltinWindowFunction(context, RowNumberFun::Name, {})->Bind(context);
			row_number->WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
			row_number->WindowEndMutable() = WindowBoundary::CURRENT_ROW_ROWS;
			auto window = make_uniq<LogicalWindow>(binder.GenerateTableIndex());
			auto &rows = plan->children[side];
			window->SetEstimatedCardinality(rows->EstimateCardinality(context));
			window->children.push_back(std::move(rows));
			input.number_index = input.columns.size();
			auto number = AddColumn(input, row_number->GetReturnType());
			input.places[number] = ColumnBinding(window->window_index, ProjectionIndex(0));
			window->expressions.push_back(std::move(row_number));
			rows = std::move(window);
		}
		ShareRows(side);
	}

	static ColumnBinding AddColumn(Input &input, const LogicalType &type) {
		ColumnBinding binding(input.new_index, ProjectionIndex(input.columns.size()));
		input.columns.push_back({binding, type});
		return binding;
	}

	//! Computes the calls of the current conditions in a projection below the join.
	void AddAnswers(idx_t side) {
		auto &input = inputs[side];
		vector<unique_ptr<Expression>> checks;
		for (auto &mark : input.marks) {
			checks.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::BOOLEAN, mark));
		}
		for (auto &condition : first_conditions) {
			// The join may not check a condition such as code::INTEGER > 3 for all of these rows.
			if (ReadsOnly(condition, side) && (input.has_exact_partners || !CanFail(condition.GetJoinExpression()))) {
				checks.push_back(condition.GetJoinExpression().Copy());
			}
		}
		// The columns before the answers keep their positions, which the join can refer to.
		vector<unique_ptr<Expression>> expressions;
		for (auto &column : input.columns) {
			expressions.push_back(make_uniq<BoundColumnRefExpression>(column.type, column.binding));
		}
		for (auto &condition : current_conditions) {
			VisitCalls(condition, side, [&](unique_ptr<Expression> &call, bool is_condition) {
				auto type = call->GetReturnType();
				expressions.push_back(AnswerIf(checks, std::move(call), is_condition));
				call = make_uniq<BoundColumnRefExpression>(type, AddColumn(input, type));
			});
		}
		for (auto &expression : expressions) {
			duckdb_ai::UpdateColumns(expression, input.places);
		}
		auto table_index = binder.GenerateTableIndex();
		for (idx_t i = 0; i < input.columns.size(); i++) {
			input.places[input.columns[i].binding] = ColumnBinding(table_index, ProjectionIndex(i));
		}
		auto &rows = plan->children[side];
		auto projection = make_uniq<LogicalProjection>(table_index, std::move(expressions));
		projection->SetEstimatedCardinality(rows->EstimateCardinality(context));
		projection->children.push_back(std::move(rows));
		rows = std::move(projection);
	}

	//! Returns an expression that is NULL for the rows that need no answer.
	unique_ptr<Expression> AnswerIf(const vector<unique_ptr<Expression>> &checks, unique_ptr<Expression> answer,
	                                bool is_condition) const {
		vector<unique_ptr<Expression>> needed;
		for (auto expressions : {&checks, &guards}) {
			for (auto &expression : *expressions) {
				needed.push_back(expression->Copy());
			}
		}
		if (is_condition) {
			// DuckDB computes both sides of an OR, except in a condition.
			needed.push_back(std::move(answer));
			answer = make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		}
		if (needed.empty()) {
			return answer;
		}
		auto no_answer = make_uniq<BoundConstantExpression>(Value(answer->GetReturnType()));
		return make_uniq<BoundCaseExpression>(
		    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(needed)), std::move(answer),
		    std::move(no_answer));
	}

	//! Restores the columns that the operators above expect.
	void AddOutput(const vector<Column> &output) {
		auto table_index = binder.GenerateTableIndex();
		vector<unique_ptr<Expression>> expressions;
		CorrelatedColumnBindingReplacer replacer;
		for (auto &column : output) {
			replacer.replacement_bindings.emplace_back(column.binding,
			                                           ColumnBinding(table_index, ProjectionIndex(expressions.size())));
			expressions.push_back(make_uniq<BoundColumnRefExpression>(column.type, column.binding));
			for (auto &input : inputs) {
				duckdb_ai::UpdateColumns(expressions.back(), input.places);
			}
		}
		if (expressions.empty()) {
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
		auto cardinality = plan->EstimateCardinality(context);
		auto projection = make_uniq<LogicalProjection>(table_index, std::move(expressions));
		projection->SetEstimatedCardinality(cardinality);
		projection->children.push_back(std::move(plan));
		plan = std::move(projection);
		// Later tables can read earlier ones.
		for (idx_t i = shared_rows.size(); i > 0; i--) {
			auto &rows = shared_rows[i - 1];
			auto column_count = rows.second->GetColumnBindings().size();
			plan = make_uniq<LogicalMaterializedCTE>("ai_join_rows", rows.first, column_count, std::move(rows.second),
			                                         std::move(plan), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
			plan->SetEstimatedCardinality(cardinality);
		}
		replacer.stop_operator = *plan;
		replacer.VisitOperator(*root);
	}

	ClientContext &context;
	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! The join.
	unique_ptr<LogicalOperator> &plan;
	JoinType join_type;
	//! Whether several operators can read the rows of a table.
	bool can_share_rows;
	//! Whether the join is a step of a recursive query, which runs many times.
	bool is_recursive;
	//! The number of rows that a LIMIT above the join needs at first, or 0.
	idx_t first_block;

	vector<Input> inputs;
	vector<JoinCondition> conditions;
	//! Which of the conditions of a comparison join were comparisons, in its own order.
	vector<bool> were_comparisons;
	//! The conditions whose calls move next.
	vector<reference<JoinCondition>> current_conditions;
	//! Whether one of them compares the two tables. DuckDB computes both sides for all rows then.
	bool calls_in_comparison = false;
	//! The conditions that can rule out rows before these calls.
	vector<JoinCondition> first_conditions;
	//! The parts of a condition that a row must pass before it needs the current call.
	vector<unique_ptr<Expression>> guards;
	//! The tables that several operators read.
	vector<std::pair<TableIndex, unique_ptr<LogicalOperator>>> shared_rows;
};

//! Returns whether DuckDB can sort both tables to find the pairs of a range such as time BETWEEN start AND stop. It
//! does not do so in a query that has a common table expression.
bool IsLargeRangeJoin(ClientContext &context, const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return false;
	}
	idx_t range_count = 0;
	return !op.Cast<LogicalComparisonJoin>().HasEquality(range_count) && range_count > 1 &&
	       std::all_of(op.children.begin(), op.children.end(), [&](const unique_ptr<LogicalOperator> &child) {
		       return child->EstimateCardinality(context) >= Settings::Get<MergeJoinThresholdSetting>(context);
	       });
}

//! Finds the operators that have a model call at or below them.
bool FindCallers(LogicalOperator &op, reference_set_t<LogicalOperator> &callers) {
	bool calls_model = CallsModel(op);
	for (auto &child : op.children) {
		calls_model = FindCallers(*child, callers) || calls_model;
	}
	if (calls_model) {
		callers.insert(op);
	}
	return calls_model;
}

//! Returns whether the operator joins two tables on conditions after the optimizer.
bool IsOptimizedJoin(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_ANY_JOIN || op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN ||
	       op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
}

//! Returns whether the filter drops the rows that a mark join below it marks, as NOT IN does.
bool DropsMarkedRows(const LogicalOperator &filter, const LogicalJoin &join) {
	return IsFilter(filter) && join.join_type == JoinType::MARK &&
	       std::any_of(filter.expressions.begin(), filter.expressions.end(),
	                   [&](const unique_ptr<Expression> &condition) {
		                   if (condition->GetExpressionType() != ExpressionType::OPERATOR_NOT) {
			                   return false;
		                   }
		                   auto &mark = *condition->Cast<BoundOperatorExpression>().GetChildren()[0];
		                   return mark.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		                          mark.Cast<BoundColumnRefExpression>().Binding().table_index == join.mark_index;
	                   });
}

//! Leaves out the rows that the joins of a plan drop before the model sees them. A recursive query joins only the rows
//! of its last step.
void DropRows(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &root,
              unique_ptr<LogicalOperator> &plan, reference_set_t<LogicalOperator> &callers,
              reference_set_t<LogicalOperator> &new_joins, bool drops_marked_rows, idx_t first_block) {
	if (!callers.count(*plan) || plan->type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
		return;
	}
	bool is_limit = plan->type == LogicalOperatorType::LOGICAL_LIMIT;
	if (is_limit) {
		first_block = GetFirstBlock(plan->Cast<LogicalLimit>());
	}
	reference<LogicalOperator> op = *plan;
	if (IsOptimizedJoin(*plan) && !new_joins.count(*plan) &&
	    DroppedRows(context, binder, root, plan, callers, new_joins, drops_marked_rows, first_block).Apply()) {
		DropRows(context, binder, root, plan->children[0], callers, new_joins, false, 0);
	}
	for (idx_t i = 0; i < op.get().children.size(); i++) {
		auto &child = op.get().children[i];
		drops_marked_rows = IsOptimizedJoin(*child) && DropsMarkedRows(op, child->Cast<LogicalJoin>());
		DropRows(context, binder, root, child, callers, new_joins, drops_marked_rows,
		         is_limit || StreamsInput(op, i) ? first_block : 0);
	}
}

void MoveJoinCalls(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &root,
                   unique_ptr<LogicalOperator> &plan, bool can_share_rows, bool is_recursive, idx_t first_block) {
	is_recursive = is_recursive || plan->type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
	bool is_limit = plan->type == LogicalOperatorType::LOGICAL_LIMIT;
	if (is_limit) {
		first_block = GetFirstBlock(plan->Cast<LogicalLimit>());
	}
	for (idx_t i = 0; i < plan->children.size(); i++) {
		MoveJoinCalls(context, binder, root, plan->children[i], can_share_rows, is_recursive,
		              is_limit || StreamsInput(*plan, i) ? first_block : 0);
	}
	if (IsOptimizedJoin(*plan) && CallsModel(*plan)) {
		JoinModelCalls(context, binder, root, plan, can_share_rows, is_recursive, first_block).Apply();
	}
}

//! Finds model calls that DuckDB bound several times although the query has them once, and replaces them with copies of
//! the first. DuckDB copies the arguments of a macro, among others: NULLIF(ai_complete(body), 'x') stands for
//! CASE WHEN ai_complete(body) = 'x' THEN NULL ELSE ai_complete(body) END.
class RepeatedModelCalls {
public:
	explicit RepeatedModelCalls(ClientContext &context_p) : context(context_p) {
	}

	void Replace(LogicalOperator &op) {
		calls.clear();
		LogicalOperatorVisitor::EnumerateExpressions(op,
		                                             [&](unique_ptr<Expression> *expression) { Replace(*expression); });
		for (auto &child : op.children) {
			Replace(*child);
		}
	}

private:
	//! An expression, and which of its children comes next in a path.
	struct Step {
		reference<const Expression> expression;
		idx_t child_index;
	};
	//! A call and the expressions around it, from the outside in.
	using Path = vector<Step>;

	void Replace(unique_ptr<Expression> &expression) {
		path.push_back({*expression, 0});
		auto call = IsModelCall(*expression) ? FindOriginal() : nullptr;
		if (call) {
			expression = call->Copy();
		} else {
			ExpressionIterator::EnumerateChildren(*expression, [&](unique_ptr<Expression> &child) {
				Replace(child);
				path.back().child_index++;
			});
		}
		path.pop_back();
	}

	//! Returns the earlier call that the current one is a copy of.
	optional_ptr<const Expression> FindOriginal() {
		for (auto &call : calls) {
			if (IsCopy(call)) {
				return call.back().expression.get();
			}
		}
		calls.push_back(path);
		return nullptr;
	}

	//! Returns whether the current call and an earlier one come from one call. All their parts then have the same
	//! position in the query, except where a macro uses its argument twice.
	bool IsCopy(const Path &call) {
		auto &expression = path.back().expression.get();
		auto &other = call.back().expression.get();
		if (!expression.HasQueryLocation() || !expression.Equals(other) || !HaveSameParts(expression, other)) {
			return false;
		}
		for (idx_t i = 1; i <= MinValue(call.size(), path.size()); i++) {
			auto &left = path[path.size() - i];
			auto &right = call[call.size() - i];
			if (RefersToSameObject(left.expression, right.expression) || left.child_index != right.child_index ||
			    left.expression.get().GetExpressionType() != right.expression.get().GetExpressionType() ||
			    FunctionName(left.expression) != FunctionName(right.expression)) {
				return true;
			}
			if (!HaveSameLocation(left.expression, right.expression)) {
				return AreInOneMacro(path, path.size() - i, call, call.size() - i);
			}
		}
		return true;
	}

	//! Returns whether both expressions come from the same words of a query or macro. Some copies have no position.
	static bool HaveSameLocation(const Expression &left, const Expression &right) {
		return !left.HasQueryLocation() || !right.HasQueryLocation() ||
		       left.GetQueryLocation() == right.GetQueryLocation();
	}

	//! Returns whether all parts of the expressions have the same position.
	static bool HaveSameParts(const Expression &left, const Expression &right) {
		vector<reference<const Expression>> left_parts;
		vector<reference<const Expression>> right_parts;
		ExpressionIterator::EnumerateChildren(left, [&](const Expression &child) { left_parts.push_back(child); });
		ExpressionIterator::EnumerateChildren(right, [&](const Expression &child) { right_parts.push_back(child); });
		return std::equal(left_parts.begin(), left_parts.end(), right_parts.begin(), right_parts.end(),
		                  [](const Expression &left_part, const Expression &right_part) {
			                  return HaveSameLocation(left_part, right_part) && HaveSameParts(left_part, right_part);
		                  });
	}

	static string FunctionName(const Expression &expression) {
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::BOUND_AGGREGATE:
			return expression.Cast<BoundAggregateExpression>().Function().GetName().GetIdentifierName();
		case ExpressionClass::BOUND_FUNCTION:
			return expression.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName();
		default:
			return "";
		}
	}

	//! Returns whether a macro has parts with the positions of both expressions. It then uses an argument twice, such
	//! as CASE WHEN x > 0.8 THEN 'high' WHEN x > 0.5 THEN 'medium' END.
	bool AreInOneMacro(const Path &left, idx_t left_index, const Path &right, idx_t right_index) {
		if (macros.empty()) {
			FindMacros();
		}
		return std::any_of(macros.begin(), macros.end(), [&](const ParsedExpression &body) {
			return HasPart(body, left, left_index) && HasPart(body, right, right_index);
		});
	}

	void FindMacros() {
		for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
			auto &catalog = database->GetCatalog();
			if (!catalog.IsDuckCatalog()) {
				continue;
			}
			catalog.ScanSchemas(context, [&](SchemaCatalogEntry &schema) {
				schema.Scan(context, CatalogType::MACRO_ENTRY, [&](CatalogEntry &entry) {
					if (entry.type != CatalogType::MACRO_ENTRY) {
						return;
					}
					for (auto &macro : entry.Cast<ScalarMacroCatalogEntry>().macros) {
						macros.push_back(*macro->Cast<ScalarMacroFunction>().expression);
					}
				});
			});
		}
	}

	//! Returns whether the body of a macro has the expression at this index of a path. The outermost part of the body
	//! has the position of the macro's call instead of its own, and is in another operator if it has aggregates.
	static bool HasPart(const ParsedExpression &body, const Path &path, idx_t index) {
		bool has_body = path[0].expression.get().GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE;
		for (idx_t i = 0; i < index; i++) {
			auto &around = path[i].expression.get();
			has_body = has_body || (CanBe(body, around, false) && body.GetQueryLocation() != around.GetQueryLocation());
		}
		return has_body && HasPartBelow(body, path, index);
	}

	//! Looks for the expression in the parts below one. The parts on the way there are around the expression too.
	static bool HasPartBelow(const ParsedExpression &part, const Path &path, idx_t index) {
		bool result = false;
		ParsedExpressionIterator::EnumerateChildren(part, [&](const ParsedExpression &child) {
			auto &expression = path[index].expression.get();
			result = result || (child.GetQueryLocation() == expression.GetQueryLocation() &&
			                    CanBe(child, expression, index + 1 == path.size()));
			for (idx_t i = 0; i < index && !result; i++) {
				auto &around = path[i].expression.get();
				// Aggregates have no position.
				if (around.HasQueryLocation() ? child.GetQueryLocation() == around.GetQueryLocation()
				                              : CanBe(child, around, false)) {
					result = HasPartBelow(child, path, index);
				}
			}
		});
		return result;
	}

	//! Returns whether DuckDB can have bound the expression from this part of a macro.
	static bool CanBe(const ParsedExpression &part, const Expression &expression, bool is_model_call) {
		switch (part.GetExpressionClass()) {
		case ExpressionClass::FUNCTION:
			// A macro with two model calls gets two answers.
			return !is_model_call && part.Cast<FunctionExpression>().FunctionName() == FunctionName(expression);
		case ExpressionClass::CASE:
		case ExpressionClass::COMPARISON:
			return part.GetExpressionType() == expression.GetExpressionType();
		case ExpressionClass::CAST: {
			// A cast that changes nothing leaves its position on the expression below, as in array_to_string().
			auto &child = part.Cast<CastExpression>().Child();
			return child.GetExpressionClass() == ExpressionClass::COLUMN_REF || CanBe(child, expression, is_model_call);
		}
		case ExpressionClass::COLUMN_REF:
			// A field of a record, such as person.name.
			return part.Cast<ColumnRefExpression>().IsQualified();
		default:
			return part.GetExpressionClass() != ExpressionClass::CONSTANT;
		}
	}

	ClientContext &context;
	//! The calls of an operator, without copies.
	vector<Path> calls;
	//! The current expression and the ones around it.
	Path path;
	//! The bodies of all scalar macros, once they are needed.
	vector<reference<const ParsedExpression>> macros;
};

//! Lets the copies of a model call share one answer. NULLIF(ai_complete(body), 'x') has two, and
//! SELECT unnest(ai_extract_record(...)) one for each field. Every copy would send its own request, and the answers can
//! differ.
class SharedModelCalls {
public:
	SharedModelCalls(Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	                 const vector<reference<LogicalOperator>> &operators_p)
	    : binder(binder_p), root(root_p), operators(operators_p), op(operators_p.back()) {
	}

	void Apply() {
		if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			SortConditions(op.Cast<LogicalFilter>());
		}
		while (auto call = FindCall()) {
			if (call->condition_index > 0) {
				SplitFilter(call->condition_index);
			} else {
				AddColumn(*call);
			}
		}
	}

private:
	enum class Outcome : uint8_t { IS_TRUE, IS_NOT_TRUE, IS_NULL };

	//! A condition that DuckDB checks before it evaluates a part of an expression.
	struct Step {
		reference<const Expression> condition;
		Outcome outcome;

		bool operator==(const Step &other) const {
			return RefersToSameObject(condition, other.condition) && outcome == other.outcome;
		}
	};

	//! A call that can give another result each time, with the places where the operator has it.
	struct Call {
		reference<const Expression> expression;
		//! The first condition of a filter that has the call.
		idx_t condition_index;
		//! The steps before each place, in the order in which DuckDB evaluates the places.
		vector<vector<Step>> places;
	};

	//! Returns whether the call can give another result each time, apart from its arguments.
	static bool IsVolatileCall(const Expression &expression) {
		if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return false;
		}
		auto &call = expression.Cast<BoundFunctionExpression>();
		auto lambda = GetLambda(call);
		return call.Function().GetStability() == FunctionStability::VOLATILE || (lambda && lambda->IsVolatile());
	}

	void AddStep(const Expression &condition, Outcome outcome) {
		steps.push_back({condition, outcome});
	}

	//! Finds the calls in an expression in the order in which DuckDB evaluates them. AND and OR stop at the condition
	//! that decides, but only in a WHERE or WHEN. In a SELECT, DuckDB computes both sides.
	void FindCalls(const Expression &expression, bool is_condition, idx_t condition_index) {
		auto step_count = steps.size();
		if (expression.GetExpressionClass() == ExpressionClass::BOUND_CASE) {
			auto &case_expression = expression.Cast<BoundCaseExpression>();
			for (auto &check : case_expression.CaseChecks()) {
				FindCalls(*check.when_expr, true, condition_index);
				AddStep(*check.when_expr, Outcome::IS_TRUE);
				FindCalls(*check.then_expr, false, condition_index);
				steps.back().outcome = Outcome::IS_NOT_TRUE;
			}
			FindCalls(case_expression.Else(), false, condition_index);
		} else if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION && is_condition) {
			auto is_and = expression.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
			for (auto &child : expression.Cast<BoundConjunctionExpression>().GetChildren()) {
				FindCalls(*child, true, condition_index);
				AddStep(*child, is_and ? Outcome::IS_TRUE : Outcome::IS_NOT_TRUE);
			}
		} else if (expression.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
			for (auto &child : expression.Cast<BoundOperatorExpression>().GetChildren()) {
				FindCalls(*child, false, condition_index);
				AddStep(*child, Outcome::IS_NULL);
			}
		} else if (IsVolatileCall(expression)) {
			for (auto &call : calls) {
				if (AreCopies(call.expression, expression)) {
					call.places.push_back(steps);
					return;
				}
			}
			FindCallsInChildren(expression, condition_index);
			calls.push_back({expression, condition_index, {steps}});
		} else {
			FindCallsInChildren(expression, condition_index);
		}
		steps.erase(steps.begin() + NumericCast<int64_t>(step_count), steps.end());
	}

	void FindCallsInChildren(const Expression &expression, idx_t condition_index) {
		ExpressionIterator::EnumerateChildren(
		    expression, [&](const Expression &child) { FindCalls(child, false, condition_index); });
	}

	//! Finds the next call that needs a column of its own.
	optional_ptr<Call> FindCall() {
		calls.clear();
		steps.clear();
		if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			for (idx_t i = 0; i < op.expressions.size(); i++) {
				FindCalls(*op.expressions[i], true, i);
				AddStep(*op.expressions[i], Outcome::IS_TRUE);
			}
		} else {
			LogicalOperatorVisitor::EnumerateExpressions(
			    op, [&](unique_ptr<Expression> *expression) { FindCalls(**expression, false, 0); });
		}
		for (auto &call : calls) {
			if (call.places.size() > 1 && IsModelCall(call.expression)) {
				auto next = FindFirstCall(call);
				if (next) {
					return next;
				}
			}
		}
		return nullptr;
	}

	//! Returns the call or one that decides which rows need it. DuckDB checks the conditions before the call twice, so
	//! the calls in them need a column first. Returns nullptr if two calls decide about each other.
	optional_ptr<Call> FindFirstCall(Call &call) {
		reference<Call> next = call;
		for (idx_t i = 0; i < calls.size(); i++) {
			auto condition_call = FindCallInConditions(next);
			if (!condition_call) {
				return next.get();
			}
			auto entry = std::find_if(calls.begin(), calls.end(),
			                          [&](const Call &other) { return AreCopies(other.expression, *condition_call); });
			if (entry == calls.end()) {
				return nullptr;
			}
			next = *entry;
		}
		return nullptr;
	}

	//! Finds another call in the conditions that decide which rows need the call.
	static optional_ptr<const Expression> FindCallInConditions(const Call &call) {
		optional_ptr<const Expression> result;
		std::function<void(const Expression &)> visit = [&](const Expression &expression) {
			if (result || AreCopies(call.expression, expression)) {
				return;
			}
			if (IsVolatileCall(expression)) {
				result = expression;
				return;
			}
			ExpressionIterator::EnumerateChildren(expression, visit);
		};
		for (auto &place : FindFirstPlaces(call)) {
			for (auto &step : place.get()) {
				visit(step.condition);
			}
		}
		return result;
	}

	//! Finds the places that DuckDB can reach without having been at another one.
	static vector<reference<const vector<Step>>> FindFirstPlaces(const Call &call) {
		vector<reference<const vector<Step>>> result;
		for (auto &place : call.places) {
			if (std::none_of(result.begin(), result.end(), [&](const vector<Step> &earlier) {
				    return earlier.size() <= place.size() && std::equal(earlier.begin(), earlier.end(), place.begin());
			    })) {
				result.push_back(place);
			}
		}
		return result;
	}

	//! Returns a condition that is true for the rows that need the call, or nullptr if all rows need it.
	static unique_ptr<Expression> NeedsCall(const Call &call) {
		vector<unique_ptr<Expression>> conditions;
		for (auto &place : FindFirstPlaces(call)) {
			if (place.get().empty()) {
				return nullptr;
			}
			conditions.push_back(PassesSteps(place));
		}
		auto result = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(conditions));
		// The condition of a later place can read the answer. It only decides about rows that had no earlier place.
		ReplaceCopies(result, call.expression, BoundConstantExpression(Value(call.expression.get().GetReturnType())));
		return result;
	}

	//! Returns a condition that is true for the rows that pass the steps. It checks them in the same order: 10 / x > 1
	//! still sees only the rows with x <> 0.
	static unique_ptr<Expression> PassesSteps(const vector<Step> &steps) {
		unique_ptr<Expression> result = make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		idx_t end = steps.size();
		while (end > 0) {
			idx_t first_true = end;
			while (first_true > 0 && steps[first_true - 1].outcome == Outcome::IS_TRUE) {
				first_true--;
			}
			idx_t begin = first_true;
			while (begin > 0 && steps[begin - 1].outcome != Outcome::IS_TRUE) {
				begin--;
			}
			auto checks = make_uniq<BoundCaseExpression>(LogicalType::BOOLEAN);
			auto no = make_uniq<BoundConstantExpression>(Value::BOOLEAN(false));
			for (idx_t i = begin; i < first_true; i++) {
				auto condition = steps[i].condition.get().Copy();
				if (steps[i].outcome == Outcome::IS_NULL) {
					auto is_not_null =
					    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN);
					is_not_null->GetChildrenMutable().push_back(std::move(condition));
					condition = std::move(is_not_null);
				}
				checks->CaseChecksMutable().push_back({std::move(condition), no->Copy()});
			}
			if (first_true < end) {
				vector<unique_ptr<Expression>> conditions;
				for (idx_t i = first_true; i < end; i++) {
					conditions.push_back(steps[i].condition.get().Copy());
				}
				checks->CaseChecksMutable().push_back(
				    {BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(conditions)),
				     std::move(result)});
				checks->ElseMutable() = std::move(no);
			} else {
				checks->ElseMutable() = std::move(result);
			}
			result = std::move(checks);
			end = begin;
		}
		return result;
	}

	static void ReplaceCopies(unique_ptr<Expression> &expression, const Expression &call,
	                          const Expression &replacement) {
		if (AreCopies(call, *expression)) {
			expression = replacement.Copy();
			return;
		}
		ExpressionIterator::EnumerateChildren(
		    *expression, [&](unique_ptr<Expression> &child) { ReplaceCopies(child, call, replacement); });
	}

	//! Moves the first conditions of a filter below it. The other conditions only see the rows that pass them.
	void SplitFilter(idx_t count) {
		auto filter = make_uniq<LogicalFilter>();
		auto end = op.expressions.begin() + NumericCast<int64_t>(count);
		std::move(op.expressions.begin(), end, std::back_inserter(filter->expressions));
		op.expressions.erase(op.expressions.begin(), end);
		AddChild(std::move(filter));
	}

	//! Computes the call in a projection below the operator.
	void AddColumn(const Call &call) {
		auto expression = call.expression.get().Copy();
		auto type = expression->GetReturnType();
		auto column = expression->Copy();
		if (auto condition = NeedsCall(call)) {
			column = make_uniq<BoundCaseExpression>(std::move(condition), std::move(column),
			                                        make_uniq<BoundConstantExpression>(Value(type)));
		}
		auto table_index = binder.GenerateTableIndex();
		vector<unique_ptr<Expression>> columns;
		columns.push_back(std::move(column));
		BoundColumnRefExpression answer(type, ColumnBinding(table_index, ProjectionIndex(0)));
		LogicalOperatorVisitor::EnumerateExpressions(
		    op, [&](unique_ptr<Expression> *place) { ReplaceCopies(*place, *expression, answer); });

		// Leave out the columns that nothing reads: DuckDB can turn a mark join into a semi join, for example, if no
		// other operator has the mark.
		column_binding_set_t used_columns;
		bool is_filter = op.type == LogicalOperatorType::LOGICAL_FILTER;
		bool knows_used_columns = !is_filter && FindUsedColumns(operators, used_columns);
		auto &child = *op.children[0];
		child.ResolveOperatorTypes();
		auto bindings = child.GetColumnBindings();
		CorrelatedColumnBindingReplacer replacer;
		for (idx_t i = 0; i < bindings.size(); i++) {
			if (!knows_used_columns || used_columns.count(bindings[i])) {
				auto index = ColumnBinding::PushExpression(
				    columns, make_uniq<BoundColumnRefExpression>(child.types[i], bindings[i]));
				replacer.replacement_bindings.emplace_back(bindings[i], ColumnBinding(table_index, index));
			}
		}
		AddChild(make_uniq<LogicalProjection>(table_index, std::move(columns)));
		replacer.BuildIndex();
		replacer.stop_operator = *op.children[0];
		replacer.VisitOperator(*root);
		if (is_filter) {
			HideFirstColumn(op.Cast<LogicalFilter>(), bindings.size());
		}
	}

	//! The operators above the filter do not expect another column.
	static void HideFirstColumn(LogicalFilter &filter, idx_t column_count) {
		if (filter.projection_map.empty()) {
			for (idx_t i = 0; i < column_count; i++) {
				filter.projection_map.emplace_back(i);
			}
		}
		for (auto &index : filter.projection_map) {
			index++;
		}
	}

	void AddChild(unique_ptr<LogicalOperator> child) {
		if (op.children[0]->has_estimated_cardinality) {
			child->SetEstimatedCardinality(op.children[0]->estimated_cardinality);
		}
		child->children.push_back(std::move(op.children[0]));
		op.children[0] = std::move(child);
	}

	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! The operators from the root down to the one that has the calls.
	const vector<reference<LogicalOperator>> &operators;
	LogicalOperator &op;

	vector<Call> calls;
	//! The conditions that DuckDB checked before the current place.
	vector<Step> steps;
};

constexpr const char *ROW_BLOCKS_NAME = "AI_ROW_BLOCKS";

class RowBlocksState : public OperatorState {
public:
	explicit RowBlocksState(idx_t block_size_p) : block_size(block_size_p) {
	}

	idx_t block_size;
	//! The rows of the current chunk that the operators above have seen.
	idx_t position = 0;
};

//! Hands on its rows in small blocks that double in size. WHERE ai_filter(...) LIMIT 5 then stops after the first
//! blocks with 5 matches, while DuckDB passes 2,048 rows at once to a filter.
class PhysicalRowBlocks : public PhysicalOperator {
public:
	PhysicalRowBlocks(PhysicalPlan &physical_plan, vector<LogicalType> types, idx_t first_block_p,
	                  idx_t estimated_cardinality)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      first_block(first_block_p) {
	}

	string GetName() const override {
		return ROW_BLOCKS_NAME;
	}

	bool ParallelOperator() const override {
		return true;
	}

	void InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const override {
		// The output only refers to the input.
		chunk.Initialize(allocator, types, vector<bool>(types.size(), false));
	}

	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &) const override {
		return make_uniq<RowBlocksState>(first_block);
	}

	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &state_p) const override {
		auto &state = state_p.Cast<RowBlocksState>();
		auto rows = MinValue<idx_t>(state.block_size, input.size() - state.position);
		state.block_size = MinValue<idx_t>(2 * state.block_size, STANDARD_VECTOR_SIZE);
		if (rows == input.size()) {
			chunk.Reference(input);
			return OperatorResultType::NEED_MORE_INPUT;
		}
		chunk.Slice(input, SelectionVector(state.position, rows), rows);
		state.position += rows;
		if (state.position < input.size()) {
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
		state.position = 0;
		return OperatorResultType::NEED_MORE_INPUT;
	}

private:
	idx_t first_block;
};

class LogicalRowBlocks : public LogicalExtensionOperator {
public:
	LogicalRowBlocks(unique_ptr<LogicalOperator> child, idx_t first_block_p) : first_block(first_block_p) {
		if (child->has_estimated_cardinality) {
			SetEstimatedCardinality(child->estimated_cardinality);
		}
		children.push_back(std::move(child));
	}

	PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &blocks = planner.Make<PhysicalRowBlocks>(types, first_block, estimated_cardinality);
		blocks.children.push_back(child);
		return blocks;
	}

	vector<ColumnBinding> GetColumnBindings() override {
		return children[0]->GetColumnBindings();
	}

	string GetName() const override {
		return ROW_BLOCKS_NAME;
	}

	bool SupportSerialization() const override {
		return false;
	}

protected:
	void ResolveTypes() override {
		types = children[0]->types;
	}

private:
	idx_t first_block;
};

//! Lets the lowest operator that calls a model see its rows in blocks. Returns whether there is one.
bool AddRowBlocks(LogicalOperator &op, idx_t first_block) {
	bool streams_rows = false;
	bool has_blocks = true;
	for (idx_t i = 0; i < op.children.size(); i++) {
		if (StreamsInput(op, i)) {
			has_blocks = AddRowBlocks(*op.children[i], first_block) && has_blocks;
			streams_rows = true;
		}
	}
	if (!streams_rows) {
		return false;
	}
	if (!has_blocks && CallsModel(op)) {
		op.children[0] = make_uniq<LogicalRowBlocks>(std::move(op.children[0]), first_block);
		has_blocks = true;
	}
	return has_blocks;
}

//! Adds row blocks below each LIMIT that can end the query early.
void LimitRowBlocks(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto first_block = GetFirstBlock(op.Cast<LogicalLimit>());
		if (first_block > 0) {
			AddRowBlocks(*op.children[0], first_block);
		}
	}
	for (auto &child : op.children) {
		LimitRowBlocks(*child);
	}
}

void AfterOptimizing(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan);

//! Returns whether the rules of another extension see the plan later. They may not know AI_ROW_BLOCKS.
bool HasLaterRules(ClientContext &context) {
	bool has_later_rules = false;
	for (auto &extension : OptimizerExtension::Iterate(context)) {
		if (extension.optimize_function) {
			has_later_rules = extension.optimize_function != AfterOptimizing;
		}
	}
	return has_later_rules;
}

//! Returns whether the copies of a call in the operator can share one answer now.
bool CanShareModelCalls(const LogicalOperator &op, bool optimized) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return true;
	case LogicalOperatorType::LOGICAL_FILTER:
		// The optimizer still adds conditions to a filter, but not below one that hides a column.
		return optimized;
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_WINDOW:
		// They hand on all columns, and the operators above do not expect another one after the optimizer.
		return !optimized;
	default:
		return false;
	}
}

//! Lets the copies of each model call share one answer.
void ShareModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, vector<reference<LogicalOperator>> &parents,
                     LogicalOperator &op, bool optimized) {
	parents.push_back(op);
	if (CanShareModelCalls(op, optimized) && CallsModel(op) && !HasSubquery(op)) {
		SharedModelCalls(binder, root, parents).Apply();
	}
	for (auto &child : op.children) {
		ShareModelCalls(binder, root, parents, *child, optimized);
	}
	parents.pop_back();
}

void ShareModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, bool optimized) {
	vector<reference<LogicalOperator>> parents;
	ShareModelCalls(binder, root, parents, *root, optimized);
}

//! Runs before DuckDB plans correlated subqueries and before its optimizer, which replace some of the operators that
//! drop rows. An optimizer extension that runs before the optimizer would switch a part of it off.
void AfterBinding(PlannerExtensionInput &input, BoundStatement &statement) {
	if (statement.plan) {
		if (PlanCallsModel(*statement.plan)) {
			InlineTables(statement.plan, false);
		}
		RepeatedModelCalls(input.context).Replace(*statement.plan);
		ShareModelCalls(input.binder, statement.plan, false);
		MoveModelCalls(input.binder, statement.plan, false);
	}
}

//! Runs after DuckDB's optimizer, which puts common table expressions in their place.
void AfterOptimizing(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (!PlanCallsModel(*plan)) {
		return;
	}
	column_binding_set_t model_columns;
	SplitJoins(plan, model_columns);
	MoveModelCalls(input.optimizer.binder, plan, true);
	bool can_share_rows =
	    !HasOperator(*plan, [&](const LogicalOperator &op) { return IsLargeRangeJoin(input.context, op); });
	if (can_share_rows) {
		reference_set_t<LogicalOperator> callers;
		reference_set_t<LogicalOperator> new_joins;
		FindCallers(*plan, callers);
		DropRows(input.context, input.optimizer.binder, plan, plan, callers, new_joins, false, 0);
	}
	MoveJoinCalls(input.context, input.optimizer.binder, plan, plan, can_share_rows, false, 0);
	ShareModelCalls(input.optimizer.binder, plan, true);
	MoveModelCalls(input.optimizer.binder, plan, true);
	SortConditions(*plan);
	if (!HasLaterRules(input.context)) {
		LimitRowBlocks(*plan);
	}
}

} // namespace

void RegisterOptimizer(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	PlannerExtension planner;
	planner.post_bind_function = AfterBinding;
	PlannerExtension::Register(config, std::move(planner));
	OptimizerExtension optimizer;
	optimizer.optimize_function = AfterOptimizing;
	OptimizerExtension::Register(config, std::move(optimizer));
}

} // namespace duckdb_ai
} // namespace duckdb
