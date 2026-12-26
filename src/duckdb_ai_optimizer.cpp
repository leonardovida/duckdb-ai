// Changes query plans so that fewer rows cost a model call. The results stay the same.

#include "duckdb_ai_optimizer.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"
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
#include "duckdb/parser/expression_util.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/logical_plan_sql_export_context.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_dependent_join.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include <algorithm>
#include <atomic>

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

//! Adds the columns of all projections and unions in a plan that need a model.
void FindModelColumns(LogicalOperator &plan, column_binding_set_t &model_columns) {
	for (auto &child : plan.children) {
		FindModelColumns(*child, model_columns);
	}
	if (IsProjection(plan)) {
		AddModelColumns(plan, model_columns);
	} else if (plan.type == LogicalOperatorType::LOGICAL_UNION) {
		auto columns = plan.GetColumnBindings();
		for (auto &child : plan.children) {
			auto child_columns = child->GetColumnBindings();
			for (idx_t i = 0; i < columns.size(); i++) {
				if (model_columns.count(child_columns[i])) {
					model_columns.insert(columns[i]);
				}
			}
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
	if (name == "%" || name == "//") {
		// Only a division by 0 or -1 can fail.
		auto &divisor = *call.GetChildren()[1];
		return divisor.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		       !(divisor.Cast<BoundConstantExpression>().GetValue() > 0);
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
	if (expression.GetExpressionType() == ExpressionType::OPERATOR_TRY) {
		return false;
	}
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

unique_ptr<Expression> MakeOperator(ExpressionType type, const LogicalType &return_type, unique_ptr<Expression> input) {
	auto result = make_uniq<BoundOperatorExpression>(type, return_type);
	result->GetChildrenMutable().push_back(std::move(input));
	return std::move(result);
}

//! Returns NULL for the rows on which the expression fails.
unique_ptr<Expression> Try(unique_ptr<Expression> expression) {
	auto type = expression->GetReturnType();
	return MakeOperator(ExpressionType::OPERATOR_TRY, type, std::move(expression));
}

//! Returns whether DuckDB computes all parts of the expression for each row.
bool ComputesAllParts(const Expression &expression) {
	switch (expression.GetExpressionType()) {
	case ExpressionType::CASE_EXPR:
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR:
	case ExpressionType::OPERATOR_COALESCE:
	case ExpressionType::OPERATOR_TRY:
		return false;
	default:
		break;
	}
	bool computes_all = true;
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { computes_all = computes_all && ComputesAllParts(child); });
	return computes_all;
}

//! Lets casts of text return NULL for the rows on which they fail, and adds conditions that find these rows. TRY would
//! be slow for many of them.
void ReplaceCasts(unique_ptr<Expression> &expression, vector<unique_ptr<Expression>> &failures) {
	ExpressionIterator::EnumerateChildren(*expression,
	                                      [&](unique_ptr<Expression> &child) { ReplaceCasts(child, failures); });
	if (!BoundCastExpression::IsCast(*expression)) {
		return;
	}
	auto &cast = expression->Cast<BoundFunctionExpression>();
	auto &text = BoundCastExpression::Child(cast);
	auto &type = expression->GetReturnType();
	// TRY_CAST can also return NULL for a part of a list, or for the text 'null' as JSON.
	if (!CanFail(cast) || text.GetReturnType() != LogicalType::VARCHAR || type.IsNested() || type.HasAlias()) {
		return;
	}
	auto value = BoundCastExpression::Create(text.Copy(), type, BoundCastExpression::GetBoundCast(cast).Copy(), true);
	failures.push_back(make_uniq<BoundConjunctionExpression>(
	    ExpressionType::CONJUNCTION_AND,
	    MakeOperator(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN, text.Copy()),
	    MakeOperator(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, value->Copy())));
	expression = std::move(value);
}

//! Returns a condition for a filter that keeps the rows on which another one is true or fails.
unique_ptr<Expression> IsTrueOrFails(const Expression &condition) {
	auto is_true = condition.Copy();
	vector<unique_ptr<Expression>> conditions;
	if (ComputesAllParts(condition)) {
		ReplaceCasts(is_true, conditions);
	}
	if (CanFail(*is_true)) {
		// Like a filter, WHEN stops at the first part of an AND or OR that decides.
		is_true =
		    make_uniq<BoundCaseExpression>(std::move(is_true), make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)),
		                                   make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)));
		is_true = BoundComparisonExpression::Create(ExpressionType::COMPARE_DISTINCT_FROM, Try(std::move(is_true)),
		                                            make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)));
	}
	conditions.insert(conditions.begin(), std::move(is_true));
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(conditions));
}

//! The alias of a condition that runs after the model and has been checked before. Starts with a control character, so
//! that no alias in a query is the same.
constexpr const char *CHECKED_NAME = "\1ai_checked";

bool IsChecked(const Expression &condition) {
	return condition.GetAlias() == CHECKED_NAME;
}

//! Returns whether the condition must run after the conditions that need a model. It may rely on them, as in WHERE
//! ai_filter(body, 'is a number') AND body::INTEGER > 5.
bool RunsAfterModel(const Expression &condition) {
	// Conditions such as random() * 10 < 1 select a part of the rows that the model should see.
	return IsChecked(condition) || (condition.IsVolatile() ? CanFailOnText(condition) : CanFail(condition));
}

//! Adds a check for a condition that runs after the model, so that the model does not see the rows that the condition
//! leaves out.
void AddFirstCheck(Expression &condition, vector<unique_ptr<Expression>> &conditions) {
	if (!IsChecked(condition) && !condition.IsVolatile()) {
		conditions.push_back(IsTrueOrFails(condition));
		condition.SetAlias(CHECKED_NAME);
	}
}

//! EXPLAIN would show the alias instead of the condition.
void ClearChecked(Expression &expression) {
	if (IsChecked(expression)) {
		expression.ClearAlias();
	}
	ExpressionIterator::EnumerateChildren(expression, [](Expression &child) { ClearChecked(child); });
}

void ClearChecked(LogicalOperator &plan) {
	LogicalOperatorVisitor::EnumerateExpressions(
	    plan, [](unique_ptr<Expression> *expression) { ClearChecked(**expression); });
	for (auto &child : plan.children) {
		ClearChecked(*child);
	}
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

unique_ptr<LogicalOperator> MakeReference(TableIndex table_index, TableIndex cte_index, vector<LogicalType> types) {
	vector<Identifier> names;
	for (idx_t i = 0; i < types.size(); i++) {
		names.emplace_back("column" + std::to_string(i));
	}
	return make_uniq<LogicalCTERef>(table_index, cte_index, std::move(types), std::move(names));
}

//! Removes common table expressions that nothing reads. DuckDB does so before it finds out from statistics that a
//! subquery has no rows, and it would ask the model for all rows of the table.
void RemoveUnreadTables(unique_ptr<LogicalOperator> &plan, unordered_set<TableIndex> &read_tables) {
	if (plan->type == LogicalOperatorType::LOGICAL_CTE_REF) {
		read_tables.insert(plan->Cast<LogicalCTERef>().cte_index);
	}
	// The query that reads the table is the last child.
	for (idx_t i = plan->children.size(); i > 0; i--) {
		RemoveUnreadTables(plan->children[i - 1], read_tables);
		if (i == 2 && plan->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
		    read_tables.find(plan->Cast<LogicalMaterializedCTE>().table_index) == read_tables.end() &&
		    !plan->children[0]->HasSideEffects()) {
			plan = std::move(plan->children[1]);
			return;
		}
	}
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

	//! Computes the answers that are not in the columns last, below an operator that needs them for a part of the rows.
	//! The joins hand on each of these rows of an input only once.
	void ComputeAfter(column_binding_set_t columns_p, reference_map_t<LogicalOperator, idx_t> joins_p = {}) {
		required_columns = std::move(columns_p);
		joins = std::move(joins_p);
		moves_conditions = false;
		Apply();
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

	//! Returns the input whose rows the operator hands on.
	optional_idx FindSource(LogicalOperator &op) const {
		auto join = joins.find(op);
		return join == joins.end() ? GetSource(op) : join->second;
	}

	//! Finds the operators from the one that drops rows down to the last projection or filter that calls a model.
	void FindOperators() {
		idx_t count = 0;
		reference<LogicalOperator> op = *plan;
		while (!HasSubquery(op)) {
			auto source = IsProjection(op) ? 0 : FindSource(op);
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
				if (can_wait && IsFilter(op) && NeedsAnswer(**expression)) {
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
		if (!moves_conditions || (!optimized && !can_skip_joins)) {
			return false;
		}
		// A filter must have another condition that drops rows first.
		return !IsFilter(*plan) ||
		       std::any_of(plan->expressions.begin(), plan->expressions.end(),
		                   [&](const unique_ptr<Expression> &condition) { return !NeedsAnswer(*condition); });
	}

	//! Returns whether the condition reads an answer or runs again after one that does.
	bool NeedsAnswer(const Expression &condition) const {
		return NeedsModel(condition, model_columns) || IsChecked(condition);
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
				// The conditions of a filter run again after the model if they can fail.
				can_run_first =
				    can_run_first && !CallsModel(**expression) &&
				    (IsFilter(op) || !ReadsColumn(**expression, source_columns) || !CanFailOnText(**expression));
			}
		});
		if (!IsJoin(op)) {
			return can_run_first;
		}
		auto &other = *op.children[1 - source];
		if (IsDependentJoin(op)) {
			// The subquery would run for more rows.
			return can_run_first && !HasOperator(other, [&](const LogicalOperator &part) {
				       return HasSubquery(part) || CallsModel(part) || ReadsAnswers(part) || CanFailOnText(part);
			       });
		}
		// DuckDB can filter the first input with the join keys of the second.
		return can_run_first && !(source == 1 && PlanCallsModel(other));
	}

	//! Returns whether the operator reads a common table expression that calls a model.
	bool ReadsAnswers(const LogicalOperator &op) const {
		return op.type == LogicalOperatorType::LOGICAL_CTE_REF && HasOperator(*root, [&](const LogicalOperator &table) {
			       return table.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
			              table.Cast<LogicalMaterializedCTE>().table_index == op.Cast<LogicalCTERef>().cte_index &&
			              PlanCallsModel(*table.children[0]);
		       });
	}

	//! Finds the columns that call a model or read the answer of a late column, and that no operator needs earlier.
	//! Conditions are late if they can wait and that saves calls.
	void FindLateCalls() {
		for (idx_t op_index = operators.size(); op_index-- > 0;) {
			auto &op = operators[op_index].get();
			if (IsFilter(op)) {
				FindLateConditions(op, op_index);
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

	void FindLateConditions(const LogicalOperator &filter, idx_t op_index) {
		auto add_conditions = [&](const std::function<bool(const Expression &)> &is_late) {
			for (auto &condition : filter.expressions) {
				if (is_late(*condition)) {
					late_conditions.insert(*condition);
				}
			}
		};
		add_conditions([&](const Expression &condition) {
			return waiting_conditions.count(condition) && ReadsColumn(condition, late_columns);
		});
		// The conditions of one filter are sorted later, but DuckDB would move these below a correlated subquery. They
		// also stay behind other late conditions, so that the model does not see more rows than before.
		if (op_index > 0 || !optimized || !late_conditions.empty()) {
			add_conditions([&](const Expression &condition) {
				return waiting_conditions.count(condition) && CallsModel(condition);
			});
		}
		if (!late_conditions.empty()) {
			add_conditions([](const Expression &condition) { return RunsAfterModel(condition); });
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
			auto projection_map = LogicalOperatorVisitor::GetProjectionMap(op, FindSource(op).GetIndex());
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
		vector<unique_ptr<Expression>> last_conditions;
		for (auto &condition : conditions) {
			if (!late_conditions.count(*condition)) {
				other_conditions.push_back(std::move(condition));
			} else if (NeedsModel(*condition, model_columns)) {
				RemoveExpression(removed, condition);
			} else {
				AddFirstCheck(*condition, other_conditions);
				last_conditions.push_back(std::move(condition));
			}
		}
		for (auto &condition : last_conditions) {
			RemoveExpression(removed, condition);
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
		for (idx_t i = 0; i < late.size(); i++) {
			RemoveUnreadColumns(i, last_columns);
			if (late[i].columns.empty()) {
				AddConditions(late[i]);
			} else {
				AddColumns(late[i]);
			}
		}
		AddOutput(last_columns);
	}

	//! Forgets the columns that only the late calls before this one have read.
	void RemoveUnreadColumns(idx_t late_index, const LateCalls &last_columns) {
		column_binding_set_t read_columns;
		auto add_columns = [&](const LateCalls &calls) {
			for (auto &expression : calls.expressions) {
				VisitColumns(*expression,
				             [&](const BoundColumnRefExpression &column) { read_columns.insert(column.Binding()); });
			}
		};
		std::for_each(late.begin() + NumericCast<int64_t>(late_index), late.end(), add_columns);
		add_columns(last_columns);
		for (auto &column : output) {
			read_columns.insert(column.binding);
		}
		for (auto entry = columns.begin(); entry != columns.end();) {
			entry = read_columns.count(entry->first) ? std::next(entry) : columns.erase(entry);
		}
	}

	//! Computes late columns next to the columns that are still needed.
	void AddColumns(LateCalls &added) {
		LateCalls calls;
		for (idx_t i = 0; i < added.columns.size(); i++) {
			auto &expression = added.expressions[i];
			UpdateColumns(expression);
			if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				// The operator only handed on another late column.
				columns.emplace(added.columns[i], expression->Cast<BoundColumnRefExpression>().Binding());
			} else {
				calls.columns.push_back(added.columns[i]);
				calls.expressions.push_back(std::move(expression));
			}
		}
		if (calls.expressions.empty() && !added.columns.empty()) {
			return;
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
		for (idx_t i = 0; i < calls.columns.size(); i++) {
			auto index = ColumnBinding::PushExpression(expressions, std::move(calls.expressions[i]));
			columns.emplace(calls.columns[i], ColumnBinding(table_index, index));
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
	bool moves_conditions = true;
	//! Joins that repeat rows, but none that need an answer, with the input that has the answers.
	reference_map_t<LogicalOperator, idx_t> joins;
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

//! Moves tables with model calls out of correlated subqueries. DuckDB joins the tables of such a subquery with the rows
//! around it before it calls volatile functions, so
//! SELECT id, (SELECT profile FROM customer_profiles c WHERE c.id = t.customer_id) FROM tickets t
//! would ask about a customer again for each of their tickets. A common table expression outside of the subquery keeps
//! the answers with the rows of their own table. DuckDB's optimizer puts it back in its place later.
class SubqueryTables {
public:
	SubqueryTables(Binder &binder_p, unique_ptr<LogicalOperator> &root_p) : binder(binder_p), root(root_p) {
	}

	void MoveOut() {
		MoveOut(root);
	}

private:
	struct Table {
		TableIndex index;
		unique_ptr<LogicalOperator> plan;
	};

	//! Adds the tables like those of a WITH clause: DuckDB looks for conditions right above a correlated subquery.
	void MoveOut(unique_ptr<LogicalOperator> &plan) {
		vector<Table> tables;
		TakeAllTables(plan, tables);
		for (auto &table : tables) {
			SubqueryTables(binder, table.plan).MoveOut();
			auto column_count = table.plan->GetColumnBindings().size();
			plan =
			    make_uniq<LogicalMaterializedCTE>("ai_subquery_table", table.index, column_count, std::move(table.plan),
			                                      std::move(plan), CTEMaterialize::CTE_MATERIALIZE_DEFAULT);
		}
	}

	//! Returns whether the operator is a step of a query. Tables stay inside of a statement or a WITH clause.
	static bool IsQueryStep(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		case LogicalOperatorType::LOGICAL_WINDOW:
		case LogicalOperatorType::LOGICAL_UNNEST:
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_DISTINCT:
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			return true;
		default:
			return IsJoin(op) || op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN ||
			       op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		}
	}

	void TakeAllTables(unique_ptr<LogicalOperator> &plan, vector<Table> &tables) {
		parents.push_back(*plan);
		for (idx_t i = 0; i < plan->children.size(); i++) {
			auto &child = plan->children[i];
			if (IsDependentJoin(*plan) && i == 1) {
				subquery_tables.clear();
				FindTables(*child, subquery_tables);
				RemoveRowNumbers(plan->Cast<LogicalDependentJoin>());
				TakeTables(child, tables);
			} else if (IsQueryStep(*plan)) {
				TakeAllTables(child, tables);
			} else if (i == 0 || plan->type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
				// Each step of a recursive query would ask for the whole table again.
				MoveOut(child);
			}
		}
		VisitSubqueries(*plan, [&](unique_ptr<LogicalOperator> &subquery) {
			SubqueryTables part(binder, subquery);
			FindTables(*subquery, part.subquery_tables);
			part.TakeTables(subquery, tables);
		});
		parents.pop_back();
	}

	//! Visits the subqueries that DuckDB did not plan yet.
	static void VisitSubqueries(LogicalOperator &op,
	                            const std::function<void(unique_ptr<LogicalOperator> &subquery)> &visitor) {
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *expression) {
			ExpressionIterator::VisitExpressionMutable<BoundSubqueryExpression>(
			    *expression, [&](BoundSubqueryExpression &subquery, unique_ptr<Expression> &) {
				    visitor(subquery.SubqueryMutable().plan);
			    });
		});
	}

	//! Takes the tables of a subquery that call a model.
	void TakeTables(unique_ptr<LogicalOperator> &plan, vector<Table> &tables) {
		if (IsOwnTable(*plan)) {
			tables.push_back(TakeTable(plan));
			return;
		}
		if (plan->type == LogicalOperatorType::LOGICAL_SECURE_VIEW) {
			// EXPLAIN must not show the inside of such a view.
			return;
		}
		if (KeepsFirstRows(*plan) && limits.insert(*plan).second) {
			// SELECT summary ... ORDER BY created_at DESC LIMIT 1 only needs the answers for the last rows.
			LateModelCalls(binder, root, parents, plan, false).Apply();
			TakeTables(plan, tables);
			return;
		}
		parents.push_back(*plan);
		for (auto &child : plan->children) {
			TakeTables(child, tables);
		}
		VisitSubqueries(*plan, [&](unique_ptr<LogicalOperator> &subquery) {
			SubqueryTables part(binder, subquery);
			part.subquery_tables = subquery_tables;
			part.TakeTables(subquery, tables);
		});
		parents.pop_back();
	}

	//! Puts a reference in the place of a table. The operators above read its columns instead.
	Table TakeTable(unique_ptr<LogicalOperator> &plan) {
		auto table_index = *GetTableIndex(*plan);
		RenameTable(*plan, binder.GenerateTableIndex());
		plan->ResolveOperatorTypes();
		auto cte_index = binder.GenerateTableIndex();
		auto reference = MakeReference(table_index, cte_index, plan->types);
		Table table {cte_index, std::move(plan)};
		plan = std::move(reference);
		return table;
	}

	//! Returns the table index of the columns of a plan such as SELECT ... ORDER BY revenue DESC LIMIT 10.
	static optional_ptr<TableIndex> GetTableIndex(LogicalOperator &plan) {
		switch (plan.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
			return plan.Cast<LogicalProjection>().table_index;
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			return plan.Cast<LogicalSetOperation>().table_index;
		default:
			auto input = GetInput(plan);
			return input ? GetTableIndex(*input) : nullptr;
		}
	}

	//! Returns the input of an operator that hands on all columns of it.
	static optional_ptr<LogicalOperator> GetInput(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_FILTER:
			return op.Cast<LogicalFilter>().projection_map.empty() ? op.children[0].get() : nullptr;
		case LogicalOperatorType::LOGICAL_ORDER_BY:
			return op.Cast<LogicalOrder>().projection_map.empty() ? op.children[0].get() : nullptr;
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_DISTINCT:
		case LogicalOperatorType::LOGICAL_SECURE_VIEW:
			return op.children[0].get();
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			// The first input is a common table expression, the second one the query that reads it.
			return op.Cast<LogicalMaterializedCTE>().correlated_columns.empty() ? op.children[1].get() : nullptr;
		default:
			return nullptr;
		}
	}

	//! Gives the columns of a plan another table index.
	static void RenameTable(LogicalOperator &plan, TableIndex new_index) {
		ColumnBindingReplacer replacer;
		for (auto &column : plan.GetColumnBindings()) {
			replacer.replacement_bindings.emplace_back(column, ColumnBinding(new_index, column.column_index));
		}
		for (optional_ptr<LogicalOperator> op = plan; op; op = GetInput(*op)) {
			replacer.VisitOperatorBindings(*op);
		}
		*GetTableIndex(plan) = new_index;
	}

	//! Returns whether the operator can keep a few rows for each row of the outer query.
	static bool KeepsFirstRows(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_SAMPLE:
		case LogicalOperatorType::LOGICAL_WINDOW:
			return true;
		case LogicalOperatorType::LOGICAL_DISTINCT:
			return op.Cast<LogicalDistinct>().distinct_type == DistinctType::DISTINCT_ON;
		default:
			return false;
		}
	}

	//! DuckDB numbers the rows of the outer query if the subquery has a volatile function, which has to run for each of
	//! them. If only the tables of the subquery call a model, it can join the values that the subquery reads instead.
	void RemoveRowNumbers(LogicalDependentJoin &join) {
		RemoveNestedRowNumbers(*join.children[1]);
		if (join.perform_delim || !CallsInTables(*join.children[1])) {
			return;
		}
		CorrelatedColumns columns;
		for (idx_t i = 0; i < join.correlated_columns.size(); i++) {
			auto &column = join.correlated_columns[i];
			if (i == join.correlated_columns.GetDelimIndex()) {
				continue;
			}
			if (TypeVisitor::Contains(
			        column.type, [](const LogicalType &type) { return type.InternalType() == PhysicalType::LIST; })) {
				// DuckDB does not compare lists for this.
				return;
			}
			columns.AddColumnToBack(column);
		}
		join.correlated_columns = std::move(columns);
		join.perform_delim = true;
	}

	void RemoveNestedRowNumbers(LogicalOperator &plan) {
		if (IsDependentJoin(plan)) {
			RemoveNestedRowNumbers(*plan.children[0]);
			RemoveRowNumbers(plan.Cast<LogicalDependentJoin>());
			return;
		}
		for (auto &child : plan.children) {
			RemoveNestedRowNumbers(*child);
		}
	}

	//! Returns whether all volatile functions of a subquery are model calls in tables of its own.
	bool CallsInTables(LogicalOperator &plan) const {
		if (IsOwnTable(plan)) {
			return true;
		}
		bool calls_in_tables = true;
		LogicalOperatorVisitor::EnumerateExpressions(plan, [&](const unique_ptr<Expression> *expression) {
			calls_in_tables = calls_in_tables && !(*expression)->IsVolatile();
		});
		for (auto &child : plan.children) {
			calls_in_tables = calls_in_tables && CallsInTables(*child);
		}
		VisitSubqueries(plan, [&](unique_ptr<LogicalOperator> &subquery) {
			calls_in_tables = calls_in_tables && CallsInTables(*subquery);
		});
		return calls_in_tables;
	}

	//! Finds the tables that the operators of a plan define.
	static void FindTables(LogicalOperator &plan, unordered_set<TableIndex> &tables) {
		for (auto &table : plan.GetTableIndex()) {
			tables.insert(table);
		}
		for (auto &child : plan.children) {
			FindTables(*child, tables);
		}
		VisitSubqueries(plan, [&](unique_ptr<LogicalOperator> &subquery) { FindTables(*subquery, tables); });
	}

	//! Returns whether the plan is a table that calls a model and reads nothing else of the query. Only the model can
	//! give it other values each time.
	bool IsOwnTable(LogicalOperator &plan) const {
		if (!GetTableIndex(plan) || !PlanCallsModel(plan) || plan.HasSideEffects()) {
			return false;
		}
		unordered_set<TableIndex> tables;
		FindTables(plan, tables);
		return !HasOperator(plan, [&](const LogicalOperator &op) {
			if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				auto cte_index = op.Cast<LogicalCTERef>().cte_index;
				return !tables.count(cte_index) && subquery_tables.count(cte_index) > 0;
			}
			bool is_dependent = HasSubquery(op);
			LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
				ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
				    **expression, [&](const BoundColumnRefExpression &column) {
					    is_dependent = is_dependent || !tables.count(column.Binding().table_index);
				    });
				is_dependent = is_dependent || IsRandom(**expression);
			});
			return is_dependent;
		});
	}

	//! Returns whether the expression has a volatile function that does not call a model, such as random().
	static bool IsRandom(const Expression &expression) {
		if (!expression.IsVolatile()) {
			return false;
		}
		bool is_random = false;
		bool has_volatile_part = false;
		auto check_part = [&](const Expression &part) {
			has_volatile_part = has_volatile_part || part.IsVolatile();
			is_random = is_random || IsRandom(part);
		};
		ExpressionIterator::EnumerateChildren(expression, check_part);
		if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			auto &call = expression.Cast<BoundFunctionExpression>();
			auto lambda = GetLambda(call);
			if (lambda) {
				check_part(*lambda);
			} else if (call.Function().GetStability() == FunctionStability::VOLATILE) {
				return is_random || !IsModelFunction(call.Function());
			}
		}
		return is_random || (!has_volatile_part && !IsModelCall(expression));
	}

	Binder &binder;
	unique_ptr<LogicalOperator> &root;
	//! The operators above the current one, from the root down.
	vector<reference<LogicalOperator>> parents;
	//! All tables of the current subquery.
	unordered_set<TableIndex> subquery_tables;
	//! The operators below which the calls that can wait are moved already.
	reference_set_t<const LogicalOperator> limits;
};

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

//! Returns when to check a part of an AND or OR: first the parts that need no model, then those that read an answer
//! from below, then others that change with each row such as random(), and last those that call a model.
idx_t GetRank(const Expression &part, const column_binding_set_t &model_columns) {
	if (CallsModel(part)) {
		return 3;
	}
	if (part.IsVolatile() || part.HasSubquery()) {
		return 2;
	}
	return ReadsColumn(part, model_columns) ? 1 : 0;
}

//! Sorts the parts of an AND or OR. A part that can fail does not see more rows than before.
void SortParts(vector<unique_ptr<Expression>> &parts, const column_binding_set_t &model_columns) {
	vector<unique_ptr<Expression>> sorted;
	for (auto &part : parts) {
		auto next = sorted.end();
		if (!CanFail(*part)) {
			next = std::find_if(sorted.begin(), sorted.end(), [&](const unique_ptr<Expression> &other) {
				return GetRank(*other, model_columns) > GetRank(*part, model_columns);
			});
		}
		sorted.insert(next, std::move(part));
	}
	parts = std::move(sorted);
}

//! Sorts the parts of each AND and OR in a WHERE or WHEN.
void SortParts(Expression &expression, bool is_condition, const column_binding_set_t &model_columns) {
	if (!NeedsModel(expression, model_columns)) {
		return;
	}
	optional_ptr<const Expression> filter;
	reference_set_t<const Expression> conditions;
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_AGGREGATE:
		filter = expression.Cast<BoundAggregateExpression>().GetFilter().get();
		break;
	case ExpressionClass::BOUND_CASE:
		for (auto &check : expression.Cast<BoundCaseExpression>().CaseChecks()) {
			conditions.insert(*check.when_expr);
		}
		break;
	case ExpressionClass::BOUND_CONJUNCTION:
		if (is_condition) {
			auto &parts = expression.Cast<BoundConjunctionExpression>().GetChildrenMutable();
			SortParts(parts, model_columns);
			for (auto &part : parts) {
				conditions.insert(*part);
			}
		}
		break;
	case ExpressionClass::BOUND_WINDOW:
		filter = expression.Cast<BoundWindowExpression>().Filter().get();
		break;
	default:
		break;
	}
	if (filter) {
		conditions.insert(*filter);
	}
	ExpressionIterator::EnumerateChildren(expression, [&](unique_ptr<Expression> &child) {
		SortParts(*child, conditions.count(*child) > 0, model_columns);
	});
}

//! Checks the conditions that call a model last. DuckDB does not sort conditions that can fail, so
//! WHERE a % 10 = 0 AND ai_filter(...) would otherwise pay for every row.
void SortConditions(LogicalOperator &op, const column_binding_set_t &model_columns) {
	bool is_filter = IsFilter(op);
	if (is_filter && CallsModel(op)) {
		vector<unique_ptr<Expression>> conditions;
		vector<unique_ptr<Expression>> checks;
		vector<unique_ptr<Expression>> model_conditions;
		vector<unique_ptr<Expression>> last_conditions;
		for (auto &condition : op.expressions) {
			if (CallsModel(*condition)) {
				model_conditions.push_back(std::move(condition));
			} else if (RunsAfterModel(*condition)) {
				AddFirstCheck(*condition, checks);
				last_conditions.push_back(std::move(condition));
			} else {
				conditions.push_back(std::move(condition));
			}
		}
		for (auto added : {&checks, &model_conditions, &last_conditions}) {
			std::move(added->begin(), added->end(), std::back_inserter(conditions));
		}
		op.expressions = std::move(conditions);
	}
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](unique_ptr<Expression> *expression) { SortParts(**expression, is_filter, model_columns); });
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

//! Returns how many rows a LIMIT needs before it ends the query, or an invalid number if it needs all of them, as
//! LIMIT 10% does.
optional_idx GetNeededRows(const LogicalLimit &limit) {
	auto type = limit.limit_val.Type();
	if (type != LimitNodeType::CONSTANT_VALUE && type != LimitNodeType::EXPRESSION_VALUE) {
		return optional_idx();
	}
	idx_t rows = 0;
	for (auto value : {&limit.limit_val, &limit.offset_val}) {
		if (value->Type() == LimitNodeType::CONSTANT_VALUE) {
			rows += MinValue<idx_t>(value->GetConstantValue(), NumericLimits<int64_t>::Maximum() / 2);
		}
	}
	return rows;
}

//! Returns how many rows a LIMIT needs at first, or 0 if DuckDB reads more than that at once.
idx_t GetFirstBlock(const LogicalLimit &limit) {
	auto rows = GetNeededRows(limit);
	return !rows.IsValid() || rows.GetIndex() >= STANDARD_VECTOR_SIZE ? 0 : MaxValue(rows.GetIndex(), SMALLEST_BLOCK);
}

//! Returns whether DuckDB passes the rows of an input on while it still reads this input.
bool StreamsInput(const LogicalOperator &op, idx_t child_index) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN: {
		// These joins only have rows of the second input, which DuckDB hands on at the end.
		auto join_type = op.Cast<LogicalJoin>().join_type;
		return child_index == 0 && join_type != JoinType::RIGHT_SEMI && join_type != JoinType::RIGHT_ANTI;
	}
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_UNNEST:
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
bool CanReadAhead(ClientContext &context, LogicalOperator &join, LogicalOperator &rows, idx_t first_block) {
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
		// A NULL counts for the rows of its own group only.
		comparison_join->TryGetMarkJoinGroupTypes(comparison_join->mark_types);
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

unique_ptr<Expression> CopyIfStable(const Expression &expression) {
	return expression.IsVolatile() ? nullptr : expression.Copy();
}

bool HasColumn(const vector<unique_ptr<Expression>> &expressions, const ColumnBinding &binding) {
	return std::any_of(expressions.begin(), expressions.end(), [&](const unique_ptr<Expression> &expression) {
		return expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		       expression->Cast<BoundColumnRefExpression>().Binding() == binding;
	});
}

//! Returns what a column of the operator is in its input, or nullptr if the operator needs the rows of the input
//! that have another value in it.
unique_ptr<Expression> GetInputColumn(LogicalOperator &op, idx_t input, const BoundColumnRefExpression &column) {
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

//! Replaces the columns of an expression that moves below an operator. Returns whether each of them has a replacement.
bool ReplaceColumns(unique_ptr<Expression> &expression,
                    const std::function<unique_ptr<Expression>(const BoundColumnRefExpression &)> &get_replacement) {
	bool can_replace = true;
	ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
	    expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &place) {
		    auto replacement = can_replace ? get_replacement(column) : nullptr;
		    can_replace = replacement != nullptr;
		    if (can_replace) {
			    place = std::move(replacement);
		    }
	    });
	return can_replace;
}

//! Returns whether the operator joins two tables on conditions after the optimizer.
bool IsOptimizedJoin(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_ANY_JOIN || op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN ||
	       op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
}

//! Returns whether the operator hands on columns of its inputs without a change.
bool HandsOnColumns(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_UNNEST:
		return true;
	default:
		return GetSource(op).IsValid() || IsOptimizedJoin(op);
	}
}

//! Returns whether a query that needs fewer rows of the operator asks the model less often. An aggregation, for
//! example, reads all rows below it, unless a join leaves out its groups. The callers are the operators that have a
//! model call at or below them.
bool SavesCalls(LogicalOperator &op, const reference_set_t<LogicalOperator> &callers, bool drops_groups) {
	if (!callers.count(op)) {
		return false;
	}
	bool is_join = IsOptimizedJoin(op) || op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
	bool is_sort = op.type == LogicalOperatorType::LOGICAL_ORDER_BY;
	for (idx_t i = 0; i < op.children.size(); i++) {
		if ((is_join || is_sort || StreamsInput(op, i)) && SavesCalls(*op.children[i], callers, drops_groups)) {
			return true;
		}
	}
	return (drops_groups && IsOptimizedJoin(op)) || (CallsModel(op) && (is_join || StreamsInput(op, 0)));
}

//! DuckDB sorts all rows for a larger LIMIT, as each thread would keep that many rows in memory.
constexpr idx_t MOST_TOP_ROWS = 5000;

//! The rows of an operator that a LIMIT needs: the first ones in an order, or any if there is no order.
struct FirstRows {
	idx_t count = 0;
	vector<BoundOrderByNode> orders;
	//! Whether the operator is below a join or UNION ALL that is below the LIMIT.
	bool is_below_join = false;
	//! Whether DuckDB stops reading the operator as soon as the LIMIT has enough rows.
	bool can_stop = false;
	//! Whether the model sees only the partners of these rows in another table.
	bool finds_partners = false;
};

//! Leaves out the rows that a join drops before the model sees them. DuckDB reads each table on its own first, so
//! FROM orders JOIN customers USING (customer_id) WHERE country = 'IT' AND ai_filter(note, '...') would pay for the
//! orders of all countries. A new join below the model call compares the rows with the other table, which is read once.
//! For ORDER BY customers.revenue DESC LIMIT 10, that join also adds the revenue to the orders, so that they can be
//! sorted before the model sees them. If both tables call the model, it sees the rows of one table first. The new join
//! then compares them with the other table before the calls of that one.
class DroppedRows {
public:
	DroppedRows(ClientContext &context_p, Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	            unique_ptr<LogicalOperator> &plan_p, reference_set_t<LogicalOperator> &callers_p,
	            reference_set_t<LogicalOperator> &new_joins_p, optional_ptr<const FirstRows> first_rows_p,
	            bool drops_marked_rows_p, idx_t first_block_p)
	    : context(context_p), binder(binder_p), root(root_p), plan(plan_p),
	      join_type(plan_p->Cast<LogicalJoin>().join_type), callers(callers_p), new_joins(new_joins_p),
	      first_rows(first_rows_p), drops_marked_rows(drops_marked_rows_p), first_block(first_block_p) {
	}

	//! Returns whether rows of a table can be left out early. The other table is complete then, with its answers.
	bool FindRows(idx_t side, bool is_reduced, bool has_few_rows) {
		table_side = side;
		other_table = &plan->children[1 - side];
		steps.clear();
		return FindRows(is_reduced, has_few_rows);
	}

	//! Returns whether rows of a table can be left out even before the other table calls the model.
	bool FindFirstRows(idx_t side) {
		table_side = side;
		return SkipCalls() && FindRows(false, false);
	}

	idx_t GetTable() const {
		return table_side;
	}

	//! Returns whether the new joins read the other table before its model calls.
	bool SkipsCalls() const {
		return !steps.empty();
	}

	//! Returns whether each remaining row of the table has a partner.
	bool LeavesPartners() const {
		return (new_type == JoinType::SEMI || new_type == JoinType::INNER) && has_all_conditions;
	}

	//! Returns the column that the new joins add for a column of the other table, or nullptr if they add none. Before
	//! Apply(), it only has a name.
	unique_ptr<Expression> GetNewColumn(const BoundColumnRefExpression &column) const {
		auto place = new_places.find(column.Binding());
		if (place == new_places.end()) {
			return nullptr;
		}
		return make_uniq<BoundColumnRefExpression>(column.GetReturnType(), place->second);
	}

	//! Adds the new joins. They and the old one read the other table from a common table expression, which AddTable()
	//! adds to the plan. Returns the new places of its columns.
	ColumnPlaces Apply() {
		auto &other = *other_table;
		other_count = other->EstimateCardinality(context);
		table_index = binder.GenerateTableIndex();
		table = std::move(other);
		ColumnPlaces new_columns;
		other = ReadTable(binder, table_index, other_columns, other_columns.size(), other_count, new_columns);
		CorrelatedColumnBindingReplacer replacer;
		for (auto &column : new_columns) {
			replacer.replacement_bindings.emplace_back(column.first, column.second);
		}
		replacer.BuildIndex();
		replacer.VisitOperator(*root);
		auto nested_type = new_type;
		if (!sort_columns.empty()) {
			auto &rows = plan->children[table_side];
			auto columns = rows->GetColumnBindings();
			added_columns = AddSortColumns(rows);
			KeepColumns(rows, columns);
			// The other places are below a join that adds the columns.
			nested_type = JoinType::SEMI;
			if (new_type == JoinType::LEFT) {
				places.clear();
			}
		}
		for (auto &place : places) {
			AddJoin(place, nested_type);
		}
		return new_columns;
	}

	//! Lets the new joins read columns of the table from their new places.
	void UpdatePlaces(const ColumnPlaces &new_columns) {
		for (auto &place : places) {
			for (auto &condition : place.conditions) {
				UpdateColumns(condition, new_columns);
			}
		}
	}

	//! Adds the common table expression above the operator that contains the joins. Returns the place of the other
	//! table.
	unique_ptr<LogicalOperator> &AddTable(unique_ptr<LogicalOperator> &query) {
		auto cardinality = query->EstimateCardinality(context);
		query = make_uniq<LogicalMaterializedCTE>("ai_join_rows", table_index, other_columns.size(), std::move(table),
		                                          std::move(query), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		query->SetEstimatedCardinality(cardinality);
		callers.insert(*query);
		return query->children[0];
	}

	//! Lets the sort keys read the columns that the new joins added.
	void UpdateSortKeys(vector<BoundOrderByNode> &orders) const {
		ColumnPlaces places_by_name;
		for (idx_t i = 0; i < added_columns.size(); i++) {
			places_by_name[new_places.at(sort_columns[i].binding)] = added_columns[i];
		}
		for (auto &order : orders) {
			UpdateColumns(order.expression, places_by_name);
		}
	}

private:
	//! A part of the plan whose rows can be left out, and the conditions with its columns on the left.
	struct Place {
		reference<unique_ptr<LogicalOperator>> rows;
		vector<JoinCondition> conditions;
	};

	//! An operator of the other table that has model calls at or below it, and the input that leads below them.
	struct Step {
		reference<LogicalOperator> op;
		idx_t input;
	};

	//! A column of the other table that the LIMIT sorts by, and what it is in the part of this table that is read.
	struct SortColumn {
		ColumnBinding binding;
		unique_ptr<Expression> value;
	};

	//! Finds the part of the other table below its model calls. Returns whether there is one.
	bool SkipCalls() {
		steps.clear();
		other_table = &plan->children[1 - table_side];
		while (callers.count(**other_table)) {
			auto &op = **other_table;
			auto inputs = GetInputs(op);
			if (inputs.size() > 1) {
				inputs.erase(std::remove_if(inputs.begin(), inputs.end(),
				                            [&](idx_t input) { return !callers.count(*op.children[input]); }),
				             inputs.end());
			}
			// A UNION ALL also has the rows of its other inputs, and only the query below the operator of a common
			// table expression can read it.
			if (inputs.size() != 1 || op.type == LogicalOperatorType::LOGICAL_UNION ||
			    op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				return false;
			}
			steps.push_back({op, inputs[0]});
			other_table = &op.children[inputs[0]];
		}
		return !steps.empty();
	}

	//! Lets an expression of the join read the other table before its model calls. Returns whether it can.
	bool SkipCalls(unique_ptr<Expression> &expression) const {
		return std::all_of(steps.begin(), steps.end(), [&](const Step &step) {
			return ReplaceColumns(expression, [&](const BoundColumnRefExpression &column) {
				return table_bindings.count(column.Binding()) ? column.Copy()
				                                              : GetInputColumn(step.op, step.input, column);
			});
		});
	}

	//! Finds the new joins with the other table. This one can be reduced to the rows with a partner, or to the few rows
	//! of the LIMIT.
	bool FindRows(bool is_reduced, bool has_few_rows) {
		auto &rows = *plan->children[table_side];
		auto &other = **other_table;
		if ((steps.empty() && !callers.count(rows)) ||
		    (!has_few_rows && (IsMuchLarger(other.EstimateCardinality(context), rows.EstimateCardinality(context)) ||
		                       (table_side == 1 && !CanReadAhead(context, *plan, other, first_block))))) {
			return false;
		}
		auto bindings = rows.GetColumnBindings();
		table_bindings = column_binding_set_t(bindings.begin(), bindings.end());
		other_columns = GetColumns(other);
		other_bindings.clear();
		for (auto &column : other_columns) {
			other_bindings.insert(column.binding);
		}
		return (FindSortColumns(is_reduced) && FindPlaces()) || (FindNewType() && FindPlaces());
	}

	//! Finds the columns of the other table that a LIMIT above the join sorts by. A row of this table can have several
	//! partners, but if the first one comes too late for the LIMIT, the row is not needed. Returns whether a new join
	//! can add the columns of the first partner.
	bool FindSortColumns(bool is_reduced) {
		sort_columns.clear();
		new_places.clear();
		// The model must not see rows of the other table that have no partner.
		bool is_outer = join_type == (table_side == 0 ? JoinType::LEFT : JoinType::RIGHT) &&
		                (is_reduced || !callers.count(**other_table));
		if (!first_rows || (!is_outer && join_type != JoinType::INNER) ||
		    (steps.empty() && !SavesCalls(*plan->children[table_side], callers, true))) {
			return false;
		}
		new_type = is_outer ? JoinType::LEFT : JoinType::INNER;
		auto index = binder.GenerateTableIndex();
		for (auto &order : first_rows->orders) {
			bool can_sort = !order.expression->IsVolatile();
			bool reads_rows = false;
			bool reads_other = false;
			VisitColumns(*order.expression, [&](const BoundColumnRefExpression &column) {
				if (table_bindings.count(column.Binding())) {
					reads_rows = true;
					return;
				}
				reads_other = true;
				if (new_places.count(column.Binding())) {
					return;
				}
				auto value = column.Copy();
				can_sort = can_sort && SkipCalls(value) && (steps.empty() || !CanFail(*value));
				new_places[column.Binding()] = ColumnBinding(index, ProjectionIndex(sort_columns.size()));
				sort_columns.push_back({column.Binding(), std::move(value)});
			});
			if (!can_sort || (reads_other && (reads_rows || CanFail(*order.expression)))) {
				return false;
			}
		}
		return !sort_columns.empty();
	}

	//! Finds the places below the table where a new join saves calls.
	bool FindPlaces() {
		places.clear();
		auto &rows = plan->children[table_side];
		bool drops_all_rows = FindPlaces(rows, GetConditions(), !callers.count(*rows));
		has_all_conditions = has_all_conditions && drops_all_rows;
		return !places.empty() && (sort_columns.empty() || has_all_conditions);
	}

	//! Finds the type of a join that leaves out rows of the table without a change of the result.
	bool FindNewType() {
		sort_columns.clear();
		new_places.clear();
		if (!KeepsRows(join_type, table_side)) {
			// A NULL in the subquery of NOT IN changes the result, so a mark must tell these rows apart.
			new_type = join_type == JoinType::MARK ? JoinType::MARK : JoinType::SEMI;
			return true;
		}
		// The rows with a partner are not needed.
		new_type = JoinType::ANTI;
		return KeepsPartners() && (join_type == JoinType::ANTI || join_type == JoinType::RIGHT_ANTI ||
		                           (join_type == JoinType::MARK && drops_marked_rows));
	}

	//! Returns whether each row of the part of the other table that is read is also in the whole table.
	bool KeepsPartners() const {
		return std::none_of(steps.begin(), steps.end(), [](const Step &step) { return CanDropRows(step.op); });
	}

	//! Returns the conditions of the join that can be checked early, with the columns of the table on the left.
	vector<JoinCondition> GetConditions() {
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
				if (table_side == 1) {
					conditions.back().Swap();
				}
			}
		}
		auto condition_count = conditions.size();
		// A key of the other table can fail. DuckDB computes the keys of the first table only if the second one has
		// rows, and never the keys of rows that a condition of the table leaves out.
		bool can_fail = table_side == 0 && KeepsPartners();
		auto kept = KeepConditions(std::move(conditions), [&](JoinCondition &condition) {
			if (!SkipCalls(condition.IsComparison() ? condition.RightReference()
			                                        : condition.JoinExpressionReference())) {
				return false;
			}
			if (!condition.IsComparison()) {
				auto &expression = condition.GetJoinExpression();
				return new_type != JoinType::MARK && sort_columns.empty() && !expression.IsVolatile() &&
				       !CanFail(expression);
			}
			return !condition.GetLHS().IsVolatile() && !condition.GetRHS().IsVolatile() &&
			       (can_fail || !CanFail(condition.GetRHS())) && (sort_columns.empty() || IsEquality(condition));
		});
		has_all_conditions = kept.size() == condition_count && KeepsPartners();
		return kept;
	}

	//! Leaves out some conditions. A row without a partner under the others can still be left out, but a row with a
	//! partner cannot, and its first partner can be a different one.
	vector<JoinCondition> KeepConditions(vector<JoinCondition> conditions,
	                                     const std::function<bool(JoinCondition &)> &check) const {
		vector<JoinCondition> kept;
		for (auto &condition : conditions) {
			if (check(condition)) {
				kept.push_back(std::move(condition));
			} else if (new_type == JoinType::ANTI || !sort_columns.empty()) {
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
		bool is_union = rows->type == LogicalOperatorType::LOGICAL_UNION;
		auto inputs = callers.count(*rows) ? GetInputs(*rows) : vector<idx_t>();
		vector<Place> free_places;
		for (auto index : inputs) {
			auto &input = rows->children[index];
			auto input_conditions = MoveConditions(*rows, index, conditions);
			bool has_all_conditions = input_conditions.size() == conditions.size();
			if (is_union && first_rows && has_all_conditions && !callers.count(*input)) {
				free_places.push_back({input, std::move(input_conditions)});
			} else if (FindPlaces(input, std::move(input_conditions), CallsModel(*rows)) && has_all_conditions) {
				count++;
			}
		}
		if (count > 0 && (!is_union || count + free_places.size() == inputs.size())) {
			// A LIMIT can count the rows of a UNION ALL if all of them have a partner, also those without a call.
			std::move(free_places.begin(), free_places.end(), std::back_inserter(places));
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
			return can_move && ReplaceColumns(expression, [&](const BoundColumnRefExpression &column) {
				       return other_bindings.count(column.Binding()) ? column.Copy()
				                                                     : GetInputColumn(op, input, column);
			       });
		});
	}

	//! Returns whether the operator leaves out rows of the inputs above.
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
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto join_type = op.Cast<LogicalJoin>().join_type;
			return join_type != JoinType::LEFT && join_type != JoinType::MARK && join_type != JoinType::RIGHT &&
			       join_type != JoinType::SINGLE;
		}
		default:
			return true;
		}
	}

	//! Adds the new joins at or below an operator, and lets the operator return the columns that they add to the rows.
	vector<ColumnBinding> AddSortColumns(unique_ptr<LogicalOperator> &op) {
		for (idx_t i = 0; i < places.size(); i++) {
			if (RefersToSameObject(places[i].rows.get(), op)) {
				auto place = std::move(places[i]);
				places.erase_at(i);
				return AddJoin(place, new_type);
			}
		}
		vector<ColumnBinding> new_columns;
		for (idx_t i = 0; i < op->children.size(); i++) {
			auto &input = op->children[i];
			auto columns = input->GetColumnBindings();
			auto input_columns = AddSortColumns(input);
			if (input_columns.empty()) {
				continue;
			}
			if (op->type != LogicalOperatorType::LOGICAL_UNION) {
				return PassColumns(*op, i, columns, std::move(input_columns));
			}
			// A UNION ALL reads the columns of its tables by position.
			columns.insert(columns.end(), input_columns.begin(), input_columns.end());
			KeepColumns(input, columns);
			new_columns = std::move(input_columns);
		}
		for (auto &column : new_columns) {
			auto &tables = op->Cast<LogicalSetOperation>();
			column = ColumnBinding(tables.table_index, ProjectionIndex(tables.column_count));
			tables.column_count++;
		}
		return new_columns;
	}

	//! Lets an operator return the new columns of its input.
	vector<ColumnBinding> PassColumns(LogicalOperator &op, idx_t input, const vector<ColumnBinding> &old_columns,
	                                  vector<ColumnBinding> new_columns) const {
		optional_ptr<LogicalAggregate> aggregate;
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			aggregate = op.Cast<LogicalAggregate>();
		}
		if (aggregate || IsProjection(op)) {
			auto &expressions = aggregate ? aggregate->groups : op.expressions;
			auto index = aggregate ? aggregate->group_index : op.Cast<LogicalProjection>().table_index;
			for (idx_t i = 0; i < new_columns.size(); i++) {
				auto type = sort_columns[i].value->GetReturnType();
				auto column = make_uniq<BoundColumnRefExpression>(std::move(type), new_columns[i]);
				new_columns[i] = ColumnBinding(index, ColumnBinding::PushExpression(expressions, std::move(column)));
			}
		}
		if (aggregate) {
			// All rows of a group have the same partner.
			for (auto &grouping_set : aggregate->grouping_sets) {
				for (auto &column : new_columns) {
					grouping_set.insert(column.column_index);
				}
			}
			aggregate->group_stats.resize(aggregate->groups.size());
		}
		auto projection_map = LogicalOperatorVisitor::GetProjectionMap(op, input);
		if (projection_map && !projection_map->empty()) {
			auto columns = op.children[input]->GetColumnBindings();
			LogicalOperatorVisitor::RemapProjectionMap(*projection_map, old_columns, columns);
			AddToProjectionMap(*projection_map, columns, new_columns);
		}
		return new_columns;
	}

	static void AddToProjectionMap(vector<ProjectionIndex> &projection_map, const vector<ColumnBinding> &input_columns,
	                               const vector<ColumnBinding> &columns) {
		for (auto &column : columns) {
			auto place = std::find(input_columns.begin(), input_columns.end(), column);
			projection_map.emplace_back(NumericCast<idx_t>(place - input_columns.begin()));
		}
	}

	//! Leaves out all other columns of an operator.
	void KeepColumns(unique_ptr<LogicalOperator> &op, const vector<ColumnBinding> &columns) {
		auto filter = make_uniq<LogicalFilter>();
		AddToProjectionMap(filter->projection_map, op->GetColumnBindings(), columns);
		filter->SetEstimatedCardinality(op->EstimateCardinality(context));
		bool calls_model = callers.count(*op) > 0;
		filter->children.push_back(std::move(op));
		if (calls_model) {
			callers.insert(*filter);
		}
		op = std::move(filter);
	}

	//! Keeps only the first partner for each join key, in the order of the LIMIT. Returns the columns that it sorts by.
	vector<ColumnBinding> KeepFirstPartners(unique_ptr<LogicalOperator> &partners, vector<JoinCondition> &conditions,
	                                        const ColumnPlaces &partner_places) {
		auto index = binder.GenerateTableIndex();
		vector<unique_ptr<Expression>> expressions;
		vector<unique_ptr<Expression>> join_keys;
		for (auto &condition : conditions) {
			auto &key = condition.RightReference();
			auto type = key->GetReturnType();
			ColumnBinding place(index, ColumnBinding::PushExpression(expressions, std::move(key)));
			key = make_uniq<BoundColumnRefExpression>(type, place);
			join_keys.push_back(key->Copy());
		}
		vector<ColumnBinding> columns;
		ColumnPlaces places;
		for (auto &column : sort_columns) {
			auto value = column.value->Copy();
			UpdateColumns(value, partner_places);
			columns.emplace_back(index, ColumnBinding::PushExpression(expressions, std::move(value)));
			places[column.binding] = columns.back();
		}
		auto modifier = make_uniq<BoundOrderModifier>();
		column_binding_set_t sorted_columns;
		for (auto &order : first_rows->orders) {
			auto key = order.expression->Copy();
			bool reads_partner = false;
			VisitColumns(*key, [&](const BoundColumnRefExpression &column) {
				reads_partner = places.count(column.Binding()) > 0;
			});
			if (!reads_partner) {
				continue;
			}
			UpdateColumns(key, places);
			if (key->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				sorted_columns.insert(key->Cast<BoundColumnRefExpression>().Binding());
			}
			modifier->orders.emplace_back(order.type, order.null_order, std::move(key));
		}
		// DuckDB looks for the first value of each column on its own. If several partners have the same sort keys, the
		// columns themselves decide, so that all values come from one partner.
		for (idx_t i = 0; i < columns.size(); i++) {
			if (!sorted_columns.count(columns[i])) {
				auto type = sort_columns[i].value->GetReturnType();
				auto key = make_uniq<BoundColumnRefExpression>(std::move(type), columns[i]);
				modifier->orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST, std::move(key));
			}
		}
		auto projection = make_uniq<LogicalProjection>(index, std::move(expressions));
		projection->SetEstimatedCardinality(other_count);
		projection->children.push_back(std::move(partners));
		auto distinct = make_uniq<LogicalDistinct>(std::move(join_keys), DistinctType::DISTINCT_ON);
		distinct->order_by = std::move(modifier);
		distinct->SetEstimatedCardinality(other_count);
		distinct->children.push_back(std::move(projection));
		partners = std::move(distinct);
		return columns;
	}

	//! Adds a new join. Returns the columns that it adds to the rows for the sort keys.
	vector<ColumnBinding> AddJoin(Place &place, JoinType type) {
		auto &rows = place.rows.get();
		ColumnPlaces new_columns;
		auto partners = ReadTable(binder, table_index, other_columns, other_columns.size(), other_count, new_columns);
		for (auto &condition : place.conditions) {
			UpdateColumns(condition, new_columns);
		}
		std::stable_partition(place.conditions.begin(), place.conditions.end(),
		                      [](const JoinCondition &condition) { return condition.IsComparison(); });
		vector<ColumnBinding> join_columns;
		if (type == JoinType::INNER || type == JoinType::LEFT) {
			join_columns = KeepFirstPartners(partners, place.conditions, new_columns);
		}
		bool calls_model = callers.count(*rows) > 0;
		auto columns = GetColumns(*rows);
		auto join = JoinRows(context, type, std::move(rows), std::move(partners), std::move(place.conditions));
		new_joins.insert(*join);
		if (calls_model) {
			callers.insert(*join);
		}
		if (type != JoinType::MARK) {
			rows = std::move(join);
			return join_columns;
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
		return join_columns;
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
	//! The rows of the join that a LIMIT needs, if there is one.
	optional_ptr<const FirstRows> first_rows;
	//! Whether the query drops the rows that a mark join marks, as NOT IN does.
	bool drops_marked_rows;
	//! The number of rows that a LIMIT above the join needs at first, or 0.
	idx_t first_block;

	//! The table whose rows can be left out.
	idx_t table_side = 0;
	//! The other table, or the part of it below these steps.
	optional_ptr<unique_ptr<LogicalOperator>> other_table;
	vector<Step> steps;
	//! The columns of the table in the join.
	column_binding_set_t table_bindings;
	JoinType new_type = JoinType::SEMI;
	vector<Place> places;
	//! Whether the places have all conditions of the join and all rows of the table pass one of them.
	bool has_all_conditions = false;
	//! The columns of the table that the new joins read.
	vector<Column> other_columns;
	column_binding_set_t other_bindings;
	idx_t other_count = 0;
	//! The columns of the other table that the LIMIT sorts by. The new joins add them to the rows.
	vector<SortColumn> sort_columns;
	//! The names of the added columns before the joins exist.
	ColumnPlaces new_places;
	//! The added columns in the input of the old join.
	vector<ColumnBinding> added_columns;
	//! The common table expression with the other table.
	TableIndex table_index;
	unique_ptr<LogicalOperator> table;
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
			can_find_partners =
			    can_find_partners && !keys_can_fail && CanReadAhead(context, *plan, *plan->children[0], first_block);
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

//! Leaves out the rows that the rest of the query does not need before the model sees them. These are the rows without
//! a partner in a join, and the rows after the first ones of a LIMIT. DuckDB only looks at the LIMIT after it has read
//! all rows of a join: FROM tickets JOIN customers USING (customer_id) ORDER BY created_at DESC LIMIT 10 needs the
//! latest 10 tickets that have a customer. A recursive query joins only the rows of its last step.
class NeededRows {
public:
	NeededRows(ClientContext &context_p, Binder &binder_p, unique_ptr<LogicalOperator> &root_p, bool can_share_rows_p)
	    : context(context_p), binder(binder_p), root(root_p), can_share_rows(can_share_rows_p) {
		FindCallers(*root, callers);
	}

	void Apply() {
		Visit(root, nullptr, false, 0);
	}

private:
	void Visit(unique_ptr<LogicalOperator> &plan, unique_ptr<FirstRows> first_rows, bool drops_marked_rows,
	           idx_t first_block) {
		if (first_rows && IsFilter(*plan) && plan->expressions.empty()) {
			// The filter only hides columns, and the sort keys can read these.
			Visit(plan->children[0], std::move(first_rows), false, first_block);
			return;
		}
		bool calls_model = callers.count(*plan) > 0 && plan->type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		if (calls_model && first_rows && first_rows->finds_partners && CanAddRows(*plan)) {
			KeepRows(plan, std::move(*first_rows));
			Visit(plan, nullptr, false, 0);
			return;
		}
		DroppedTables dropped_rows;
		if (calls_model && can_share_rows && IsOptimizedJoin(*plan) && !new_joins.count(*plan)) {
			dropped_rows = FindDroppedRows(plan, first_rows.get(), drops_marked_rows, first_block);
		}
		vector<unique_ptr<FirstRows>> input_rows(plan->children.size());
		if (first_rows && !(calls_model && FindInputRows(*plan, *first_rows, dropped_rows, input_rows)) &&
		    first_rows->is_below_join && !(first_rows->can_stop && SavesCalls(*plan, callers, false))) {
			KeepRows(plan, std::move(*first_rows));
			Visit(plan, nullptr, false, 0);
			return;
		}
		if (!calls_model) {
			return;
		}
		bool is_limit = plan->type == LogicalOperatorType::LOGICAL_LIMIT;
		if (is_limit) {
			first_block = GetFirstBlock(plan->Cast<LogicalLimit>());
		}
		if (is_limit || plan->type == LogicalOperatorType::LOGICAL_TOP_N) {
			input_rows[0] = GetFirstRows(*plan);
		}
		reference<LogicalOperator> op = *plan;
		DropRows(plan, dropped_rows, input_rows);
		for (idx_t i = 0; i < op.get().children.size(); i++) {
			auto &child = op.get().children[i];
			drops_marked_rows = IsOptimizedJoin(*child) && DropsMarkedRows(op, child->Cast<LogicalJoin>());
			Visit(child, std::move(input_rows[i]), drops_marked_rows,
			      is_limit || StreamsInput(op, i) ? first_block : 0);
		}
	}

	//! The rows that a join drops, for each of its two tables, or nothing for other operators.
	using DroppedTables = vector<unique_ptr<DroppedRows>>;

	//! Finds the rows that a join drops. If both tables call the model, it sees the rows of one table first, and then
	//! only their partners in the other one. If there is a LIMIT, the first table is one whose rows it can count.
	DroppedTables FindDroppedRows(unique_ptr<LogicalOperator> &plan, optional_ptr<const FirstRows> first_rows,
	                              bool drops_marked_rows, idx_t first_block) {
		DroppedTables dropped_rows(2);
		auto get_rows = [&]() {
			return make_uniq<DroppedRows>(context, binder, root, plan, callers, new_joins, first_rows,
			                              drops_marked_rows, first_block);
		};
		auto find_first_rows = [&](idx_t table) {
			dropped_rows[table] = get_rows();
			if (!dropped_rows[table]->FindFirstRows(table)) {
				dropped_rows[table].reset();
			}
		};
		auto find_partners = [&](idx_t table, bool has_few_rows) {
			dropped_rows[table] = get_rows();
			if (!dropped_rows[table]->FindRows(table, dropped_rows[1 - table] != nullptr, has_few_rows)) {
				dropped_rows[table].reset();
			}
			return dropped_rows[table] != nullptr;
		};
		auto &tables = plan->children;
		idx_t larger = tables[1]->EstimateCardinality(context) > tables[0]->EstimateCardinality(context) ? 1 : 0;
		bool has_two_callers = callers.count(*tables[0]) && callers.count(*tables[1]);
		if (first_rows) {
			// The larger table usually has the partners of several rows, unless its calls need more than these rows.
			vector<idx_t> first_tables {larger, 1 - larger};
			if (!SavesCalls(*tables[larger], callers, true)) {
				std::swap(first_tables[0], first_tables[1]);
			}
			for (auto table : first_tables) {
				// If only one table of an inner join has calls and the LIMIT can count its rows, one step is enough.
				bool has_calls = callers.count(*tables[table]) > 0;
				bool has_one_step = !has_calls && plan->Cast<LogicalJoin>().join_type == JoinType::INNER &&
				                    SavesCalls(*tables[1 - table], callers, true);
				if (!callers.count(*tables[1 - table]) || has_one_step) {
					continue;
				}
				find_first_rows(table);
				if (NeedsFirstRows(*plan, table, *first_rows, dropped_rows) &&
				    (find_partners(1 - table, true) || has_calls)) {
					return dropped_rows;
				}
				dropped_rows[table].reset();
			}
		}
		for (auto table : {larger, 1 - larger}) {
			if (has_two_callers) {
				find_first_rows(1 - table);
			}
			if (find_partners(table, false)) {
				break;
			}
			dropped_rows[1 - table].reset();
		}
		return dropped_rows;
	}

	//! Adds the joins that leave out these rows, and looks for more of them in the table that is read first.
	void DropRows(unique_ptr<LogicalOperator> &plan, const DroppedTables &dropped_rows,
	              vector<unique_ptr<FirstRows>> &input_rows) {
		optional_ptr<DroppedRows> first_joins;
		optional_ptr<DroppedRows> partner_joins;
		for (auto &rows : dropped_rows) {
			if (rows) {
				(rows->SkipsCalls() ? first_joins : partner_joins) = rows.get();
			}
		}
		if (first_joins) {
			auto new_columns = first_joins->Apply();
			if (partner_joins) {
				partner_joins->UpdatePlaces(new_columns);
			}
			auto &other_rows = input_rows[1 - first_joins->GetTable()];
			if (other_rows) {
				for (auto &order : other_rows->orders) {
					UpdateColumns(order.expression, new_columns);
				}
			}
		}
		if (partner_joins) {
			partner_joins->Apply();
		}
		for (auto &rows : dropped_rows) {
			if (rows && input_rows[rows->GetTable()]) {
				rows->UpdateSortKeys(input_rows[rows->GetTable()]->orders);
			}
		}
		optional_ptr<unique_ptr<LogicalOperator>> first_table;
		if (partner_joins) {
			first_table = &partner_joins->AddTable(plan);
		}
		if (first_joins) {
			first_joins->AddTable(plan);
		}
		if (first_table) {
			auto first_rows = std::move(input_rows[1 - partner_joins->GetTable()]);
			if (first_rows) {
				// DuckDB reads all rows of a common table expression.
				first_rows->can_stop = false;
				first_rows->finds_partners = true;
			}
			Visit(*first_table, std::move(first_rows), false, 0);
		}
	}

	//! Returns whether the operator can have more rows than each of its inputs.
	static bool CanAddRows(const LogicalOperator &op) {
		return IsOptimizedJoin(op) || op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
		       op.type == LogicalOperatorType::LOGICAL_UNION;
	}

	//! Returns the rows that a LIMIT reads, or nullptr if their number is not known yet.
	static unique_ptr<FirstRows> GetFirstRows(LogicalOperator &op) {
		auto rows = make_uniq<FirstRows>();
		if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
			auto &top = op.Cast<LogicalTopN>();
			rows->count = top.limit + top.offset;
			for (auto &order : top.orders) {
				rows->orders.push_back(order.Copy());
			}
			return rows;
		}
		auto &limit = op.Cast<LogicalLimit>();
		if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
		    limit.offset_val.Type() == LimitNodeType::EXPRESSION_VALUE) {
			return nullptr;
		}
		rows->count = GetNeededRows(limit).GetIndex();
		rows->can_stop = true;
		return rows;
	}

	//! Finds the rows of its inputs that an operator needs for its first rows. Returns whether this leaves any out.
	bool FindInputRows(LogicalOperator &op, const FirstRows &rows, const DroppedTables &dropped_rows,
	                   vector<unique_ptr<FirstRows>> &input_rows) const {
		bool has_rows = false;
		for (auto input : GetInputs(op, rows, dropped_rows)) {
			bool saves_calls = CallsModel(op) || SavesCalls(*op.children[input], callers, can_share_rows) ||
			                   (!dropped_rows.empty() && dropped_rows[1 - input]);
			if (saves_calls) {
				input_rows[input] = GetInputRows(op, input, rows, dropped_rows);
				has_rows = has_rows || input_rows[input];
			}
		}
		return has_rows;
	}

	//! Returns whether the first rows of a join only need the first rows of this table.
	static bool NeedsFirstRows(LogicalOperator &join, idx_t table, const FirstRows &rows,
	                           const DroppedTables &dropped_rows) {
		auto inputs = GetInputs(join, rows, dropped_rows);
		return std::find(inputs.begin(), inputs.end(), table) != inputs.end() &&
		       GetInputRows(join, table, rows, dropped_rows);
	}

	//! Returns the inputs whose first rows are enough for the first rows of the operator. Each of them must be in at
	//! least one row of the operator.
	static vector<idx_t> GetInputs(const LogicalOperator &op, const FirstRows &rows,
	                               const DroppedTables &dropped_rows) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_PROJECTION:
			return {0};
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			return {1};
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
			return {0, 1};
		case LogicalOperatorType::LOGICAL_UNION: {
			vector<idx_t> inputs;
			// Without an order, DuckDB reads the next table only if the first ones have too few rows.
			if (op.Cast<LogicalSetOperation>().setop_all && !rows.orders.empty()) {
				for (idx_t i = 0; i < op.children.size(); i++) {
					inputs.push_back(i);
				}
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
		vector<idx_t> inputs;
		switch (op.Cast<LogicalJoin>().join_type) {
		case JoinType::INNER:
			for (idx_t table = 0; table < dropped_rows.size(); table++) {
				if (dropped_rows[table] && dropped_rows[table]->LeavesPartners()) {
					inputs.push_back(table);
				}
			}
			break;
		case JoinType::LEFT:
		case JoinType::MARK:
		case JoinType::SINGLE:
			inputs.push_back(0);
			break;
		case JoinType::RIGHT:
			inputs.push_back(1);
			break;
		default:
			break;
		}
		// An ASOF join picks the closest row of the second table.
		if (op.type == LogicalOperatorType::LOGICAL_ASOF_JOIN) {
			inputs.erase(std::remove(inputs.begin(), inputs.end(), 1), inputs.end());
		}
		return inputs;
	}

	//! Returns the first rows in the order of the operator, or of a sort that it does, or nullptr if the input does not
	//! have the sort keys. The new joins can add some of their columns.
	static unique_ptr<FirstRows> GetInputRows(LogicalOperator &op, idx_t input, const FirstRows &rows,
	                                          const DroppedTables &dropped_rows) {
		optional_ptr<const DroppedRows> new_joins = dropped_rows.empty() ? nullptr : dropped_rows[input].get();
		auto input_rows = make_uniq<FirstRows>();
		input_rows->count = rows.count;
		input_rows->finds_partners = rows.finds_partners;
		input_rows->is_below_join =
		    rows.is_below_join || (op.children.size() > 1 && op.type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
		input_rows->can_stop = rows.can_stop && StreamsInput(op, input);
		if (op.type == LogicalOperatorType::LOGICAL_ORDER_BY && rows.orders.empty()) {
			for (auto &order : op.Cast<LogicalOrder>().orders) {
				input_rows->orders.push_back(order.Copy());
			}
			return input_rows;
		}
		bool is_cross_product = op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		for (auto &order : rows.orders) {
			auto key = order.expression->Copy();
			if (key->IsVolatile()) {
				return nullptr;
			}
			// All rows of the input have the same partners in a cross product.
			if (is_cross_product && !ReadsInput(op, input, *key)) {
				continue;
			}
			// A cross product with an empty table computes no sort key.
			if ((is_cross_product && CanFail(*key)) ||
			    !ReplaceColumns(key, [&](const BoundColumnRefExpression &column) {
				    auto new_column = new_joins ? new_joins->GetNewColumn(column) : nullptr;
				    return new_column ? std::move(new_column) : GetInputColumn(op, input, column);
			    })) {
				return nullptr;
			}
			input_rows->orders.emplace_back(order.type, order.null_order, std::move(key));
		}
		return input_rows;
	}

	static bool ReadsInput(LogicalOperator &op, idx_t input, const Expression &expression) {
		bool reads_input = false;
		VisitColumns(expression, [&](const BoundColumnRefExpression &column) {
			reads_input = reads_input || GetInputColumn(op, input, column);
		});
		return reads_input;
	}

	//! Leaves out all other rows of the operator.
	void KeepRows(unique_ptr<LogicalOperator> &plan, FirstRows rows) {
		auto row_count = plan->EstimateCardinality(context);
		auto cardinality = MinValue(row_count, rows.count);
		if (!rows.orders.empty() && rows.count <= MOST_TOP_ROWS) {
			AddOperator(plan, make_uniq<LogicalTopN>(std::move(rows.orders), rows.count, 0), cardinality);
			return;
		}
		if (!rows.orders.empty()) {
			AddOperator(plan, make_uniq<LogicalOrder>(std::move(rows.orders)), row_count);
		}
		auto limit = BoundLimitNode::ConstantValue(NumericCast<int64_t>(rows.count));
		AddOperator(plan, make_uniq<LogicalLimit>(std::move(limit), BoundLimitNode()), cardinality);
	}

	void AddOperator(unique_ptr<LogicalOperator> &plan, unique_ptr<LogicalOperator> op, idx_t cardinality) {
		bool calls_model = callers.count(*plan) > 0;
		op->SetEstimatedCardinality(cardinality);
		op->children.push_back(std::move(plan));
		plan = std::move(op);
		if (calls_model) {
			callers.insert(*plan);
		}
	}

	ClientContext &context;
	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! Whether a table can be read twice through a common table expression.
	const bool can_share_rows;
	//! The operators that have a model call at or below them.
	reference_set_t<LogicalOperator> callers;
	//! The joins that this step added.
	reference_set_t<LogicalOperator> new_joins;
};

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

//! A condition that decides whether a row needs a part of an expression.
struct Step {
	enum class Outcome : uint8_t { IS_TRUE, IS_NOT_TRUE, IS_NOT_FALSE, IS_NULL, IS_NOT_NULL };

	reference<const Expression> condition;
	Outcome outcome;
	//! Whether DuckDB computes the part for all rows although not all need it.
	bool is_ignored = false;
	//! Keeps a condition that is not a part of the operator.
	shared_ptr<const Expression> owner = nullptr;
};

//! What a row has to pass before it needs a part of an expression, in the order of the checks.
using Place = vector<Step>;

//! How many answers of an operator can decide about each other. Each one needs a projection of its own with the
//! conditions for all others.
constexpr idx_t MOST_DECIDING_ANSWERS = 32;

//! Returns the parts of an aggregate that it needs only for the rows that pass its FILTER.
reference_set_t<const Expression> GetFilteredParts(const Expression &aggregate) {
	reference_set_t<const Expression> parts;
	if (aggregate.GetExpressionClass() == ExpressionClass::BOUND_WINDOW) {
		// The other parts of a window apply to all rows, such as its sort keys.
		for (auto &argument : aggregate.Cast<BoundWindowExpression>().GetChildren()) {
			parts.insert(*argument);
		}
		return parts;
	}
	ExpressionIterator::EnumerateChildren(aggregate, [&](const Expression &part) { parts.insert(part); });
	parts.erase(*aggregate.Cast<BoundAggregateExpression>().GetFilter());
	return parts;
}

//! Walks through the expressions of an operator in the order in which it needs their parts. DuckDB evaluates CASE and
//! COALESCE in this order, but AND and OR only in a WHERE or WHEN. In a SELECT it computes all parts, and an aggregate
//! computes its arguments also for rows that do not pass its FILTER. AddShortcuts() changes that at the end.
class NeededParts {
public:
	//! Returns whether to skip the parts of the expression.
	using Visitor = std::function<bool(NeededParts &parts, const Expression &expression, const Place &place)>;

	NeededParts(const column_binding_set_t &model_columns_p, Visitor visitor_p)
	    : model_columns(model_columns_p), visitor(std::move(visitor_p)) {
	}

	//! Visits the last of the operators, which start at the root of the plan.
	void Visit(const vector<reference<LogicalOperator>> &operators) {
		auto &op = operators.back().get();
		if (op.type == LogicalOperatorType::LOGICAL_MERGE_INTO) {
			VisitActions(op.Cast<LogicalMergeInto>());
			return;
		}
		if (IsProjection(op)) {
			// LateModelCalls can hand on columns that nothing reads.
			for (auto &column : FindOutput(operators)) {
				Visit(*op.expressions[column.column_index.GetIndex()], false);
			}
			return;
		}
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
			Visit(**expression, IsFilter(op));
			if (IsFilter(op)) {
				AddStep(**expression, Step::Outcome::IS_TRUE);
				condition_index++;
			}
		});
	}

	//! Visits the answers that a filter hands on after its conditions. The operators above only read them for the rows
	//! that pass all conditions.
	void VisitOutput(const vector<reference<LogicalOperator>> &operators) {
		if (!IsFilter(operators.back())) {
			return;
		}
		for (auto &column : FindOutput(operators)) {
			if (model_columns.count(column)) {
				visitor(*this, BoundColumnRefExpression(LogicalType::ANY, column), place);
			}
		}
	}

	void VisitParts(const Expression &expression) {
		ExpressionIterator::EnumerateChildren(expression, [&](const Expression &part) { Visit(part, false); });
	}

	//! Returns which condition of a filter the walk is in.
	idx_t ConditionIndex() const {
		return condition_index;
	}

private:
	//! Returns the columns of the last operator that the ones above read.
	static vector<ColumnBinding> FindOutput(const vector<reference<LogicalOperator>> &operators) {
		auto columns = operators.back().get().GetColumnBindings();
		column_binding_set_t read_columns;
		if (FindUsedColumns(vector<reference<LogicalOperator>>(operators.begin(), operators.end() - 1), read_columns)) {
			columns.erase(std::remove_if(columns.begin(), columns.end(),
			                             [&](const ColumnBinding &column) { return !read_columns.count(column); }),
			              columns.end());
		}
		return columns;
	}

	//! Visits the actions of a MERGE INTO. Each row gets the first one that fits it.
	void VisitActions(LogicalMergeInto &merge) {
		for (auto &entry : merge.actions) {
			AddMatchSteps(merge, entry.first);
			for (auto &action : entry.second) {
				auto step_count = place.size();
				if (action->condition) {
					Visit(*action->condition, true);
					AddStep(*action->condition, Step::Outcome::IS_TRUE);
				}
				for (auto &value : action->expressions) {
					Visit(*value, false);
				}
				RemoveSteps(step_count);
				if (!action->condition) {
					break;
				}
				AddStep(*action->condition, Step::Outcome::IS_NOT_TRUE);
			}
			RemoveSteps(0);
		}
	}

	//! Adds the steps for the rows of a MERGE INTO that have a partner in both tables or in one of them only.
	void AddMatchSteps(LogicalMergeInto &merge, MergeActionCondition rows) {
		auto &input = *merge.children[0];
		input.ResolveOperatorTypes();
		auto columns = input.GetColumnBindings();
		auto add_step = [&](idx_t index, bool is_null) {
			if (IsProjection(input) &&
			    input.expressions[index]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				// DropMatchedRows left out all other rows.
				return;
			}
			auto column = make_shared_ptr<BoundColumnRefExpression>(input.types[index], columns[index]);
			place.push_back({*column, is_null ? Step::Outcome::IS_NULL : Step::Outcome::IS_NOT_NULL, false, column});
		};
		if (merge.source_marker.IsValid()) {
			bool has_source = rows != MergeActionCondition::WHEN_NOT_MATCHED_BY_SOURCE;
			add_step(merge.source_marker.GetIndex(), !has_source);
			if (!has_source) {
				return;
			}
		}
		if (merge.actions.count(MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET)) {
			add_step(merge.row_id_start, rows == MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET);
		}
	}

	void Visit(const Expression &expression, bool is_condition) {
		if (visitor(*this, expression, place)) {
			return;
		}
		auto step_count = place.size();
		if (expression.GetExpressionClass() == ExpressionClass::BOUND_CASE) {
			auto &case_expression = expression.Cast<BoundCaseExpression>();
			for (auto &check : case_expression.CaseChecks()) {
				auto check_step = place.size();
				Visit(*check.when_expr, true);
				AddStep(*check.when_expr, Step::Outcome::IS_TRUE);
				Visit(*check.then_expr, false);
				RemoveSteps(check_step);
				AddStep(*check.when_expr, Step::Outcome::IS_NOT_TRUE);
			}
			Visit(case_expression.Else(), false);
		} else if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
			VisitConjunction(expression, is_condition);
		} else if (expression.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
			for (auto &child : expression.Cast<BoundOperatorExpression>().GetChildren()) {
				Visit(*child, false);
				AddStep(*child, Step::Outcome::IS_NULL);
			}
		} else if (expression.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
			VisitAggregate(expression, expression.Cast<BoundAggregateExpression>().GetFilter());
		} else if (expression.GetExpressionClass() == ExpressionClass::BOUND_WINDOW) {
			VisitAggregate(expression, expression.Cast<BoundWindowExpression>().Filter());
		} else {
			VisitParts(expression);
		}
		RemoveSteps(step_count);
	}

	void VisitConjunction(const Expression &conjunction, bool is_condition) {
		vector<reference<const Expression>> parts;
		for (auto &part : conjunction.Cast<BoundConjunctionExpression>().GetChildren()) {
			parts.push_back(*part);
		}
		auto outcome = Step::Outcome::IS_NOT_TRUE;
		if (conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
			outcome = is_condition ? Step::Outcome::IS_TRUE : Step::Outcome::IS_NOT_FALSE;
		}
		if (!is_condition) {
			Sort(parts);
		}
		for (auto &part : parts) {
			Visit(part, is_condition);
			AddStep(part, outcome, !is_condition);
		}
	}

	void VisitAggregate(const Expression &aggregate, const unique_ptr<Expression> &filter) {
		if (!filter) {
			VisitParts(aggregate);
			return;
		}
		auto filtered_parts = GetFilteredParts(aggregate);
		ExpressionIterator::EnumerateChildren(aggregate, [&](const Expression &part) {
			if (!filtered_parts.count(part) && !RefersToSameObject(part, *filter)) {
				Visit(part, false);
			}
		});
		vector<reference<const Expression>> conditions;
		SplitAnd(*filter, conditions);
		Sort(conditions);
		for (auto &condition : conditions) {
			Visit(condition, true);
			AddStep(condition, Step::Outcome::IS_TRUE, true);
		}
		ExpressionIterator::EnumerateChildren(aggregate, [&](const Expression &part) {
			if (filtered_parts.count(part)) {
				Visit(part, false);
			}
		});
	}

	static void SplitAnd(const Expression &expression, vector<reference<const Expression>> &parts) {
		if (expression.GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
			parts.push_back(expression);
			return;
		}
		for (auto &part : expression.Cast<BoundConjunctionExpression>().GetChildren()) {
			SplitAnd(*part, parts);
		}
	}

	void Sort(vector<reference<const Expression>> &parts) const {
		std::stable_sort(parts.begin(), parts.end(), [&](const Expression &left, const Expression &right) {
			return GetRank(left, model_columns) < GetRank(right, model_columns);
		});
	}

	//! Adds the step, as one for each part of an AND that must be true or an OR that must not.
	void AddStep(const Expression &condition, Step::Outcome outcome, bool is_ignored = false) {
		auto type = condition.GetExpressionType();
		if ((type == ExpressionType::CONJUNCTION_AND && outcome == Step::Outcome::IS_TRUE) ||
		    (type == ExpressionType::CONJUNCTION_OR && outcome == Step::Outcome::IS_NOT_TRUE)) {
			for (auto &part : condition.Cast<BoundConjunctionExpression>().GetChildren()) {
				AddStep(*part, outcome, is_ignored);
			}
			return;
		}
		bool is_null_test = type == ExpressionType::OPERATOR_IS_NULL || type == ExpressionType::OPERATOR_IS_NOT_NULL;
		if (is_null_test && outcome != Step::Outcome::IS_NULL) {
			bool is_null = (type == ExpressionType::OPERATOR_IS_NULL) == (outcome != Step::Outcome::IS_NOT_TRUE);
			auto &input = *condition.Cast<BoundOperatorExpression>().GetChildren()[0];
			place.push_back({input, is_null ? Step::Outcome::IS_NULL : Step::Outcome::IS_NOT_NULL, is_ignored});
			return;
		}
		place.push_back({condition, outcome, is_ignored});
	}

	void RemoveSteps(idx_t new_count) {
		place.erase(place.begin() + NumericCast<int64_t>(new_count), place.end());
	}

	//! The columns below the operator that need a model.
	const column_binding_set_t &model_columns;
	Visitor visitor;
	//! The place of the current part.
	Place place;
	idx_t condition_index = 0;
};

bool HaveSameCondition(const Step &left, const Step &right) {
	return RefersToSameObject(left.condition, right.condition) ||
	       (left.condition.get().Equals(right.condition) && !left.condition.get().IsVolatile());
}

//! Returns whether each row passes exactly one of the two steps.
bool AreOpposite(const Step &left, const Step &right) {
	using Outcome = Step::Outcome;
	auto have_outcomes = [&](Outcome first, Outcome second) {
		return (left.outcome == first && right.outcome == second) || (left.outcome == second && right.outcome == first);
	};
	return (have_outcomes(Outcome::IS_TRUE, Outcome::IS_NOT_TRUE) ||
	        have_outcomes(Outcome::IS_NULL, Outcome::IS_NOT_NULL)) &&
	       HaveSameCondition(left, right);
}

//! Returns whether another place has all rows that pass the steps of this one except for the one with the index.
bool HasOtherRows(const Place &other, const Place &place, idx_t index) {
	bool has_opposite = false;
	bool has_rows = std::all_of(other.begin(), other.end(), [&](const Step &step) {
		if (AreOpposite(step, place[index])) {
			has_opposite = true;
			return true;
		}
		for (idx_t i = 0; i < place.size(); i++) {
			if (i != index && step.outcome == place[i].outcome && HaveSameCondition(step, place[i])) {
				return true;
			}
		}
		return false;
	});
	return has_rows && has_opposite;
}

//! Leaves out the steps that only tell two places apart, such as a row with a partner in another table and one without.
//! The places still have the same rows.
void JoinPlaces(vector<Place> &places) {
	bool has_changed = places.size() <= MOST_DECIDING_ANSWERS;
	while (has_changed) {
		has_changed = false;
		for (auto &place : places) {
			for (idx_t i = place.size(); i-- > 0;) {
				if (std::any_of(places.begin(), places.end(),
				                [&](const Place &other) { return HasOtherRows(other, place, i); })) {
					place.erase(place.begin() + NumericCast<int64_t>(i));
					has_changed = true;
				} else if (CanFail(place[i].condition)) {
					// The steps before can leave out the rows on which it fails.
					break;
				}
			}
		}
	}
}

//! Returns whether each row that passes the second place also passes the first one.
bool Includes(const Place &place, const Place &later_place) {
	for (idx_t i = 0; i < place.size(); i++) {
		auto &step = place[i];
		auto is_same = [&](const Step &other) {
			return step.outcome == other.outcome && HaveSameCondition(step, other);
		};
		// Most places start with the same steps.
		if ((i >= later_place.size() || !is_same(later_place[i])) &&
		    std::none_of(later_place.begin(), later_place.end(), is_same)) {
			return false;
		}
	}
	return true;
}

//! Finds the places that some rows reach without having been at another one. If all rows reach one, it is the last.
vector<reference<const Place>> FindFirstPlaces(const vector<Place> &places) {
	vector<reference<const Place>> result;
	for (auto &place : places) {
		if (std::none_of(result.begin(), result.end(),
		                 [&](const Place &earlier_place) { return Includes(earlier_place, place); })) {
			result.push_back(place);
		}
	}
	return result;
}

bool IsBoolean(const Expression &expression, bool value) {
	return expression.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
	       expression.Cast<BoundConstantExpression>().GetValue() == Value::BOOLEAN(value);
}

//! Returns whether DuckDB knows the result of a comparison from the ranges of its columns, except for NULLs.
bool IsConstantOrNull(const Expression &expression) {
	return expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	       expression.Cast<BoundFunctionExpression>().Function().GetName() == ConstantOrNullFun::Name;
}

//! Returns whether the expression is what PassesStep() makes for a condition that must not be true.
bool IsNotTrueTest(const Expression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
		return false;
	}
	auto &test = expression.Cast<BoundCaseExpression>();
	return test.CaseChecks().size() == 1 && IsBoolean(*test.CaseChecks()[0].then_expr, false) &&
	       IsBoolean(test.Else(), true);
}

//! Returns a condition that is true for the rows that pass the step.
unique_ptr<Expression> PassesStep(const Step &step) {
	auto condition = step.condition.get().Copy();
	switch (step.outcome) {
	case Step::Outcome::IS_TRUE:
		return condition;
	case Step::Outcome::IS_NULL:
		return MakeOperator(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, std::move(condition));
	case Step::Outcome::IS_NOT_NULL:
		return MakeOperator(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN, std::move(condition));
	case Step::Outcome::IS_NOT_FALSE:
		return BoundComparisonExpression::Create(ExpressionType::COMPARE_DISTINCT_FROM, std::move(condition),
		                                         make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)));
	default:
		// DuckDB stops at the first part of an AND or OR that decides only if it is a condition itself.
		auto fails = make_uniq<BoundCaseExpression>(LogicalType::BOOLEAN);
		fails->CaseChecksMutable().push_back(
		    {std::move(condition), make_uniq<BoundConstantExpression>(Value::BOOLEAN(false))});
		fails->ElseMutable() = make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		return std::move(fails);
	}
}

//! Returns a condition that is true for the rows that pass the steps. A WHEN checks them in the same order: 10 / x > 1
//! still sees only the rows with x <> 0.
unique_ptr<Expression> PassesSteps(const Place &steps) {
	vector<unique_ptr<Expression>> conditions;
	for (auto &step : steps) {
		conditions.push_back(PassesStep(step));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(conditions));
}

//! Returns a condition that is true for the rows that reach one of the places, or nullptr if all rows do.
unique_ptr<Expression> ReachesPlaces(const vector<Place> &places) {
	auto first_places = FindFirstPlaces(places);
	if (first_places.back().get().empty()) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> conditions;
	for (auto &place : first_places) {
		conditions.push_back(PassesSteps(place));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(conditions));
}

//! Splits an AND or OR into its parts, also if it is nested.
void SplitConjunction(ExpressionType type, unique_ptr<Expression> expression, vector<unique_ptr<Expression>> &parts) {
	if (expression->GetExpressionType() != type) {
		parts.push_back(std::move(expression));
		return;
	}
	for (auto &part : expression->Cast<BoundConjunctionExpression>().GetChildrenMutable()) {
		SplitConjunction(type, std::move(part), parts);
	}
}

//! Returns the column behind the function with which DuckDB compresses or restores it.
const Expression &SkipCompression(const Expression &expression) {
	reference<const Expression> column = expression;
	while (column.get().GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &call = column.get().Cast<BoundFunctionExpression>();
		auto &name = call.Function().GetName().GetIdentifierName();
		if (!StringUtil::StartsWith(name, "__internal_compress") &&
		    !StringUtil::StartsWith(name, "__internal_decompress")) {
			break;
		}
		column = *call.GetChildren()[0];
	}
	return column;
}

//! Finds the operator of a common table expression.
optional_ptr<LogicalOperator> FindTable(LogicalOperator &plan, TableIndex cte_index) {
	if (plan.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
	    plan.Cast<LogicalMaterializedCTE>().table_index == cte_index) {
		return plan;
	}
	for (auto &child : plan.children) {
		auto table = FindTable(*child, cte_index);
		if (table) {
			return table;
		}
	}
	return nullptr;
}

//! Returns whether the column is the ID of a row in the table, which is never NULL.
bool IsRowId(LogicalOperator &root, LogicalOperator &table, const Expression &expression) {
	auto &column = SkipCompression(expression);
	if (column.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	auto &binding = column.Cast<BoundColumnRefExpression>().Binding();
	switch (table.type) {
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		auto &reference = table.Cast<LogicalCTERef>();
		auto definition = FindTable(root, reference.cte_index);
		if (!definition || binding.table_index != reference.table_index) {
			return false;
		}
		auto &rows = *definition->children[0];
		auto columns = rows.GetColumnBindings();
		return IsRowId(root, rows,
		               BoundColumnRefExpression(column.GetReturnType(), columns[binding.column_index.GetIndex()]));
	}
	case LogicalOperatorType::LOGICAL_FILTER:
		return IsRowId(root, *table.children[0], column);
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = table.Cast<LogicalGet>();
		return binding.table_index == get.table_index && get.GetColumnIndex(binding).IsVirtualColumn();
	}
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return binding.table_index == table.Cast<LogicalProjection>().table_index &&
		       IsRowId(root, *table.children[0], *table.expressions[binding.column_index]);
	default:
		return false;
	}
}

//! Returns whether the column of a joined table is NULL only in the rows without a partner in this table.
bool ShowsPartner(LogicalOperator &root, LogicalOperator &join, idx_t table, const Expression &expression) {
	if (IsRowId(root, *join.children[table], expression)) {
		return true;
	}
	if (join.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return false;
	}
	auto &column = SkipCompression(expression);
	auto &conditions = join.Cast<LogicalComparisonJoin>().conditions;
	return std::any_of(conditions.begin(), conditions.end(), [&](const JoinCondition &condition) {
		return condition.IsComparison() && condition.GetComparisonType() != ExpressionType::COMPARE_DISTINCT_FROM &&
		       condition.GetComparisonType() != ExpressionType::COMPARE_NOT_DISTINCT_FROM &&
		       (table == 0 ? condition.GetLHS() : condition.GetRHS()).Equals(column);
	});
}

//! Returns the expression for the rows for which the condition is true, and NULL for the others.
unique_ptr<Expression> ComputeIf(unique_ptr<Expression> condition, unique_ptr<Expression> expression) {
	auto null = make_uniq<BoundConstantExpression>(Value(expression->GetReturnType()));
	return make_uniq<BoundCaseExpression>(std::move(condition), std::move(expression), std::move(null));
}

//! Lets the copies of a model call share one answer. NULLIF(ai_complete(body), 'x') has two, and
//! SELECT unnest(ai_extract_record(...)) one for each field. Every copy would send its own request, and the answers can
//! differ.
class SharedModelCalls {
public:
	SharedModelCalls(Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	                 const vector<reference<LogicalOperator>> &operators_p, column_binding_set_t &model_columns_p,
	                 bool optimized_p)
	    : binder(binder_p), root(root_p), operators(operators_p), op(operators_p.back()),
	      model_columns(model_columns_p), optimized(optimized_p) {
	}

	void Apply() {
		while (auto call = FindCall()) {
			if (call->condition_index > 0) {
				SplitFilter(call->condition_index);
			} else {
				AddColumn(*call);
			}
		}
	}

private:
	//! A call that can give another result each time, with the places where the operator has it.
	struct Call {
		reference<const Expression> expression;
		//! The first condition of a filter that has the call.
		idx_t condition_index;
		vector<Place> places;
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

	//! Finds the calls of the operator, in the order in which it needs them, and the answers that it reads from below.
	void FindCalls() {
		calls.clear();
		answers.clear();
		NeededParts walk(model_columns, [&](NeededParts &parts, const Expression &expression, const Place &place) {
			if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &column = expression.Cast<BoundColumnRefExpression>().Binding();
				if (model_columns.count(column)) {
					answers[column].push_back(place);
				}
			}
			if (!IsVolatileCall(expression)) {
				return false;
			}
			auto copy = FindCopy(expression);
			if (copy) {
				copy->places.push_back(place);
				return true;
			}
			parts.VisitParts(expression);
			calls.push_back({expression, parts.ConditionIndex(), {place}});
			return true;
		});
		walk.Visit(operators);
		walk.VisitOutput(operators);
	}

	optional_ptr<Call> FindCopy(const Expression &expression) {
		for (auto &call : calls) {
			if (AreCopies(call.expression, expression)) {
				return call;
			}
		}
		return nullptr;
	}

	//! Finds the next call that needs a column of its own.
	optional_ptr<Call> FindCall() {
		FindCalls();
		for (auto &call : calls) {
			if (call.places.size() > 1 && IsModelCall(call.expression)) {
				auto next = FindFirstCall(call);
				if (next) {
					return next;
				}
			}
		}
		return optimized && deciding_count++ < MOST_DECIDING_ANSWERS ? FindDecidingCall() : nullptr;
	}

	//! Finds a call that decides which rows need another answer, as the first one in the SELECT list
	//! ai_filter(body, 'a') AND ai_filter(body, 'b') does. DuckDB computes both unless the first one has a column.
	optional_ptr<Call> FindDecidingCall() {
		for (auto &call : calls) {
			auto result = IsModelCall(call.expression) ? FindDecidingCall(call.places, false) : nullptr;
			if (result) {
				return result;
			}
		}
		for (auto &entry : answers) {
			auto result = FindDecidingCall(entry.second, true);
			if (result) {
				return result;
			}
		}
		return nullptr;
	}

	//! Finds a call that decides which rows need the call or answer with these places.
	optional_ptr<Call> FindDecidingCall(const vector<Place> &places, bool is_below) {
		auto first_places = FindFirstPlaces(places);
		if (first_places.back().get().empty()) {
			return nullptr;
		}
		for (auto &place : first_places) {
			for (auto &step : place.get()) {
				// DuckDB computes an answer below the operator for all rows, also if a CASE decides about it.
				auto call = is_below || step.is_ignored ? FindVolatileCall(step.condition) : nullptr;
				auto result = call ? FindFirstCall(*call) : nullptr;
				if (result) {
					return result;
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
			next = *condition_call;
		}
		return nullptr;
	}

	//! Finds another call in the conditions that decide which rows need the call.
	optional_ptr<Call> FindCallInConditions(const Call &call) {
		for (auto &place : FindFirstPlaces(call.places)) {
			for (auto &step : place.get()) {
				auto other = FindVolatileCall(step.condition, call.expression.get());
				if (other) {
					return other;
				}
			}
		}
		return nullptr;
	}

	//! Finds the first call in an expression that can give another result each time.
	optional_ptr<Call> FindVolatileCall(const Expression &expression,
	                                    optional_ptr<const Expression> ignored_call = nullptr) {
		if (ignored_call && AreCopies(*ignored_call, expression)) {
			return nullptr;
		}
		if (IsVolatileCall(expression)) {
			return FindCopy(expression);
		}
		optional_ptr<Call> result;
		ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) {
			result = result ? result : FindVolatileCall(child, ignored_call);
		});
		return result;
	}

	//! Returns a condition that is true for the rows that need the call, or nullptr if all rows need it.
	static unique_ptr<Expression> NeedsCall(const Call &call) {
		auto result = ReachesPlaces(call.places);
		if (result) {
			// The condition of a later place can read the answer. It only decides about rows that had no earlier place.
			ReplaceCopies(result, call.expression,
			              BoundConstantExpression(Value(call.expression.get().GetReturnType())));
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
			column = ComputeIf(std::move(condition), std::move(column));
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
		AddModelColumns(*op.children[0], model_columns);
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
	//! The columns below the operator that need a model.
	column_binding_set_t &model_columns;
	//! Whether DuckDB's optimizer is done with the plan.
	bool optimized;

	vector<Call> calls;
	column_binding_map_t<vector<Place>> answers;
	idx_t deciding_count = 0;
};

//! The partners in a joined table that a condition looks for.
struct Partners {
	//! The join of the two tables.
	reference<LogicalOperator> join;
	//! The input of the join that has the partners.
	idx_t table;
	//! The keys of the partners, and how the keys of a row compare with them.
	vector<unique_ptr<Expression>> keys;
	vector<ExpressionType> comparisons;
	//! The conditions that a partner has to pass on its own.
	vector<unique_ptr<Expression>> filters;

	bool Equals(const Partners &other) const {
		return RefersToSameObject(join, other.join) && table == other.table && comparisons == other.comparisons &&
		       ExpressionUtil::ListEquals(keys, other.keys) && ExpressionUtil::SetEquals(filters, other.filters);
	}
};

//! The most mark joins below a model call.
constexpr idx_t MOST_PARTNER_JOINS = 32;

//! Finds the rows of a table that have a partner in another one. In the end, a mark join below the model call does
//! that, but the condition that needs it can move to other places before. It has a call in the place of the mark until
//! then, with the keys of the row as arguments.
class PartnerMarks {
public:
	PartnerMarks(ClientContext &context_p, Binder &binder_p, unique_ptr<LogicalOperator> &root_p, bool can_share_rows_p)
	    : context(context_p), binder(binder_p), root(root_p), can_share_rows(can_share_rows_p) {
		FindRepeatedJoins(*root, false);
	}

	ClientContext &GetContext() const {
		return context;
	}

	LogicalOperator &GetPlan() const {
		return *root;
	}

	//! Returns whether the query is EXPLAIN (SQL), which cannot show a mark join that compares ranges.
	bool IsShownAsSQL() const {
		return root->type == LogicalOperatorType::LOGICAL_EXPLAIN &&
		       root->Cast<LogicalExplain>().explain_type == ExplainType::EXPLAIN_SQL;
	}

	//! Returns whether mark joins can read this input of the join before the join itself does. DuckDB keeps its rows in
	//! memory then.
	bool CanShareRows(const LogicalOperator &join, idx_t table) const {
		auto &rows = *join.children[table];
		if (!can_share_rows || repeated_joins.count(join)) {
			return false;
		}
		// DuckDB reads the first table only if the second one has rows, so it must not fail before.
		return IsShared(rows) ||
		       (!PlanCallsModel(rows) &&
		        !IsMuchLarger(rows.EstimateCardinality(context),
		                      join.children[1 - table]->EstimateCardinality(context)) &&
		        (table == 1 || !HasOperator(rows, [](const LogicalOperator &op) { return CanFail(op); })));
	}

	//! Returns a condition that is true for the rows with one of these partners.
	unique_ptr<Expression> HasPartner(Partners rows, vector<unique_ptr<Expression>> keys) {
		idx_t index = 0;
		while (index < partners.size() && !partners[index].Equals(rows)) {
			index++;
		}
		if (index == partners.size()) {
			partners.push_back(std::move(rows));
		}
		return MakeCall(index, std::move(keys));
	}

	//! Returns whether a mark join has to compute a part of the condition.
	static bool NeedsJoin(const Expression &condition) {
		bool needs_join = IsCall(condition);
		ExpressionIterator::EnumerateChildren(
		    condition, [&](const Expression &child) { needs_join = needs_join || NeedsJoin(child); });
		return needs_join;
	}

	//! Lets a condition that is not in the plan read the tables that the new joins share.
	void FollowTables(unique_ptr<Expression> &condition) const {
		for (auto &places : shared_columns) {
			UpdateColumns(condition, places);
		}
	}

	//! Adds the mark joins for a condition of the operator below it. Returns false if these are too many.
	bool AddJoins(LogicalOperator &op, unique_ptr<Expression> &condition) {
		vector<reference<const Expression>> calls;
		FindCalls(*condition, calls);
		idx_t count = calls.size();
		reference<LogicalOperator> input = *op.children[0];
		while (FindPartners(input).IsValid()) {
			input = *input.get().children[0];
			count++;
		}
		// A mark join above the other join would not see its table.
		if (count > MOST_PARTNER_JOINS || std::any_of(calls.begin(), calls.end(), [&](const Expression &call) {
			    return FindOperator(op.children[0], partners[GetIndex(call)].join);
		    })) {
			return false;
		}
		ReplaceCalls(op, condition);
		FollowTables(condition);
		return true;
	}

	//! Changes the conditions of answers that moved above a join: only rows without a partner need these.
	void LeaveJoin(LogicalOperator &plan, const LogicalOperator &join) const {
		if (RefersToSameObject(plan, join)) {
			return;
		}
		LogicalOperatorVisitor::EnumerateExpressions(
		    plan, [&](unique_ptr<Expression> *expression) { LeaveJoin(*expression, join); });
		for (auto &child : plan.children) {
			LeaveJoin(*child, join);
		}
	}

	//! Lets the condition move below the operator if that is a mark join from here.
	void RemoveMark(const LogicalOperator &op, unique_ptr<Expression> &condition) const {
		auto index = FindPartners(op);
		if (!index.IsValid()) {
			return;
		}
		auto &join = op.Cast<LogicalComparisonJoin>();
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    condition, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &place) {
			    if (column.Binding().table_index != join.mark_index) {
				    return;
			    }
			    vector<unique_ptr<Expression>> keys;
			    for (auto &key : join.conditions) {
				    keys.push_back(key.GetLHS().Copy());
			    }
			    place = MakeCall(index.GetIndex(), std::move(keys));
		    });
	}

private:
	//! Starts with a control character, so that no function in a query has the same name.
	static constexpr const char *HAS_PARTNER_NAME = "\1ai_has_partner";

	//! Finds the joins in recursive queries, which DuckDB runs once for each step.
	void FindRepeatedJoins(const LogicalOperator &plan, bool is_repeated) {
		is_repeated = is_repeated || plan.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		if (is_repeated && IsOptimizedJoin(plan)) {
			repeated_joins.insert(plan);
		}
		for (auto &child : plan.children) {
			FindRepeatedJoins(*child, is_repeated);
		}
	}

	bool IsShared(const LogicalOperator &rows) const {
		return rows.type == LogicalOperatorType::LOGICAL_CTE_REF &&
		       FindTable(*root, rows.Cast<LogicalCTERef>().cte_index);
	}

	static unique_ptr<Expression> MakeCall(idx_t index, vector<unique_ptr<Expression>> keys) {
		vector<LogicalType> types {LogicalType::UBIGINT};
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(make_uniq<BoundConstantExpression>(Value::UBIGINT(index)));
		for (auto &key : keys) {
			types.push_back(key->GetReturnType());
			arguments.push_back(std::move(key));
		}
		ScalarFunction function(HAS_PARTNER_NAME, std::move(types), LogicalType::BOOLEAN,
		                        [](DataChunk &, ExpressionState &, Vector &) {
			                        throw InvalidInputException("Only a mark join finds the partners of a row");
		                        });
		return make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(arguments), nullptr);
	}

	static bool IsCall(const Expression &expression) {
		return expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
		       expression.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName() == HAS_PARTNER_NAME;
	}

	static idx_t GetIndex(const Expression &call) {
		auto &arguments = call.Cast<BoundFunctionExpression>().GetChildren();
		return arguments[0]->Cast<BoundConstantExpression>().GetValue().GetValue<idx_t>();
	}

	void LeaveJoin(unique_ptr<Expression> &condition, const LogicalOperator &join) const {
		ExpressionIterator::EnumerateChildren(*condition,
		                                      [&](unique_ptr<Expression> &child) { LeaveJoin(child, join); });
		if (IsCall(*condition) && RefersToSameObject(partners[GetIndex(*condition)].join.get(), join)) {
			condition = make_uniq<BoundConstantExpression>(Value::BOOLEAN(false));
		}
	}

	//! Returns the index of the partners that a mark join from here finds, or nothing for other operators.
	optional_idx FindPartners(const LogicalOperator &op) const {
		if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    op.Cast<LogicalJoin>().join_type != JoinType::MARK) {
			return optional_idx();
		}
		auto entry = new_joins.find(op.Cast<LogicalJoin>().mark_index);
		return entry == new_joins.end() ? optional_idx() : entry->second;
	}

	//! Finds the different calls in a condition.
	static void FindCalls(const Expression &condition, vector<reference<const Expression>> &calls) {
		if (IsCall(condition) && std::none_of(calls.begin(), calls.end(),
		                                      [&](const Expression &other) { return other.Equals(condition); })) {
			calls.push_back(condition);
		}
		ExpressionIterator::EnumerateChildren(condition, [&](const Expression &child) { FindCalls(child, calls); });
	}

	void ReplaceCalls(LogicalOperator &op, unique_ptr<Expression> &condition) {
		ExpressionIterator::EnumerateChildren(*condition,
		                                      [&](unique_ptr<Expression> &child) { ReplaceCalls(op, child); });
		if (IsCall(*condition)) {
			condition = AddJoin(op, condition->Cast<BoundFunctionExpression>());
		}
	}

	//! Adds the mark join for a call, unless the operator has it already. Returns its column.
	unique_ptr<Expression> AddJoin(LogicalOperator &op, BoundFunctionExpression &call) {
		auto &arguments = call.GetChildrenMutable();
		auto index = GetIndex(call);
		reference<LogicalOperator> input = *op.children[0];
		for (auto other = FindPartners(input); other.IsValid(); other = FindPartners(input)) {
			auto &join = input.get().Cast<LogicalComparisonJoin>();
			if (other.GetIndex() == index && HaveSameKeys(join, arguments)) {
				return GetMark(join);
			}
			input = *join.children[0];
		}
		ShareRows(partners[index]);
		vector<unique_ptr<Expression>> keys;
		auto rows = ReadPartners(partners[index], keys);
		vector<JoinCondition> conditions;
		for (idx_t i = 0; i < keys.size(); i++) {
			auto &row_key = arguments[i + 1];
			FollowTables(row_key);
			conditions.emplace_back(std::move(row_key), std::move(keys[i]), partners[index].comparisons[i]);
		}
		auto &place = op.children[0];
		auto join = JoinRows(context, JoinType::MARK, std::move(place), std::move(rows), std::move(conditions));
		// Only the rows with a partner count, so NULL is the same as false.
		join->Cast<LogicalComparisonJoin>().mark_types.clear();
		join->mark_index = binder.GenerateTableIndex();
		new_joins.emplace(join->mark_index, index);
		auto mark = GetMark(*join);
		place = std::move(join);
		return mark;
	}

	//! Lets the join read the partners from a common table expression, which mark joins can read too.
	void ShareRows(const Partners &rows) {
		auto &join = rows.join.get();
		auto &table = join.children[rows.table];
		if (IsShared(*table)) {
			return;
		}
		auto table_index = binder.GenerateTableIndex();
		auto columns = GetColumns(*table);
		auto cardinality = table->EstimateCardinality(context);
		auto definition = std::move(table);
		ColumnPlaces places;
		table = ReadTable(binder, table_index, columns, columns.size(), cardinality, places);
		CorrelatedColumnBindingReplacer replacer;
		for (auto &place : places) {
			replacer.replacement_bindings.emplace_back(place.first, place.second);
		}
		replacer.BuildIndex();
		replacer.VisitOperator(*root);
		for (auto &other : partners) {
			for (auto expressions : {&other.keys, &other.filters}) {
				for (auto &expression : *expressions) {
					UpdateColumns(expression, places);
				}
			}
		}
		shared_columns.push_back(std::move(places));
		auto &query = *FindOperator(root, join);
		cardinality = query->EstimateCardinality(context);
		query = make_uniq<LogicalMaterializedCTE>("ai_join_rows", table_index, columns.size(), std::move(definition),
		                                          std::move(query), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		query->SetEstimatedCardinality(cardinality);
	}

	//! Finds the place of an operator in the plan.
	static optional_ptr<unique_ptr<LogicalOperator>> FindOperator(unique_ptr<LogicalOperator> &plan,
	                                                              const LogicalOperator &op) {
		if (RefersToSameObject(*plan, op)) {
			return plan;
		}
		for (auto &child : plan->children) {
			auto place = FindOperator(child, op);
			if (place) {
				return place;
			}
		}
		return nullptr;
	}

	//! Reads the partners again. Adds the places of their keys.
	unique_ptr<LogicalOperator> ReadPartners(const Partners &rows, vector<unique_ptr<Expression>> &keys) {
		auto &table = *rows.join.get().children[rows.table];
		auto columns = GetColumns(table);
		auto cardinality = table.EstimateCardinality(context);
		ColumnPlaces places;
		auto plan =
		    ReadTable(binder, table.Cast<LogicalCTERef>().cte_index, columns, columns.size(), cardinality, places);
		for (auto &key : rows.keys) {
			keys.push_back(key->Copy());
			UpdateColumns(keys.back(), places);
		}
		auto filter = make_uniq<LogicalFilter>();
		filter->SetEstimatedCardinality(cardinality);
		filter->children.push_back(std::move(plan));
		for (auto &condition : rows.filters) {
			auto copy = condition->Copy();
			UpdateColumns(copy, places);
			// More partners count without a condition that needs too many joins.
			if (AddJoins(*filter, copy)) {
				filter->expressions.push_back(std::move(copy));
			}
		}
		return filter->expressions.empty() ? std::move(filter->children[0]) : std::move(filter);
	}

	static bool HaveSameKeys(const LogicalComparisonJoin &join, const vector<unique_ptr<Expression>> &arguments) {
		for (idx_t i = 0; i < join.conditions.size(); i++) {
			if (!join.conditions[i].GetLHS().Equals(*arguments[i + 1])) {
				return false;
			}
		}
		return true;
	}

	static unique_ptr<Expression> GetMark(const LogicalJoin &join) {
		return make_uniq<BoundColumnRefExpression>(LogicalType::BOOLEAN,
		                                           ColumnBinding(join.mark_index, ProjectionIndex(0)));
	}

	ClientContext &context;
	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! Whether a table can be read twice through a common table expression.
	const bool can_share_rows;
	reference_set_t<const LogicalOperator> repeated_joins;
	//! What the calls look for. The first argument of a call is an index.
	vector<Partners> partners;
	//! The indexes of the partners that the new mark joins find.
	unordered_map<TableIndex, idx_t> new_joins;
	//! Where the columns of the tables are that several joins share.
	vector<ColumnPlaces> shared_columns;
};

//! Conditions of which a row has to pass at least one.
class Alternatives {
public:
	//! Adds an alternative that has all of these conditions.
	void Add(vector<unique_ptr<Expression>> new_conditions) {
		if (new_conditions.empty()) {
			is_true = true;
			return;
		}
		conditions.push_back(
		    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(new_conditions)));
	}

	bool IsTrue() const {
		return is_true;
	}

	bool IsFalse() const {
		return !is_true && conditions.empty();
	}

	//! Returns the alternatives as conditions that a row has to pass: none if all rows do.
	vector<unique_ptr<Expression>> Take() {
		vector<unique_ptr<Expression>> result;
		if (!is_true) {
			result.push_back(conditions.empty() ? make_uniq<BoundConstantExpression>(Value::BOOLEAN(false))
			                                    : BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR,
			                                                                         std::move(conditions)));
		}
		return result;
	}

private:
	bool is_true = false;
	vector<unique_ptr<Expression>> conditions;
};

//! The most marks that the conditions on a joined table can need for the rows of one place.
constexpr idx_t MOST_PARTNER_MARKS = 8;

//! Moves a condition on the rows of a join to one of its tables. The row of a table needs an answer if it is needed for
//! one of its partners, or without one. In
//! SELECT coalesce(manual.label, tickets.label) FROM tickets LEFT JOIN manual USING (id)
//! these are the tickets that have a partner without a label, and those that have none. The new condition can be true
//! for more rows, but not for fewer.
class JoinedCondition {
public:
	JoinedCondition(PartnerMarks &marks_p, LogicalOperator &join_p, idx_t table_p)
	    : marks(marks_p), join(join_p), table(table_p),
	      keeps_rows(KeepsRows(join_p.Cast<LogicalJoin>().join_type, table_p)) {
		auto columns = join.children[1 - table]->GetColumnBindings();
		partner_columns = column_binding_set_t(columns.begin(), columns.end());
		FindConditions();
	}

	//! Returns nullptr if the condition can be true for all rows of the table.
	unique_ptr<Expression> Move(unique_ptr<Expression> condition) {
		vector<unique_ptr<Expression>> places;
		SplitConjunction(ExpressionType::CONJUNCTION_OR, std::move(condition), places);
		for (auto &place : places) {
			AddPlace(std::move(place));
		}
		Alternatives result;
		for (auto &rows : needed_rows) {
			auto needed = FindNeededRows(rows);
			if (needed.IsFalse()) {
				continue;
			}
			for (auto &step : needed.Take()) {
				rows.steps.push_back(std::move(step));
			}
			result.Add(std::move(rows.steps));
		}
		if (result.IsTrue()) {
			return nullptr;
		}
		return std::move(result.Take()[0]);
	}

private:
	//! The rows of the table that pass some steps on their own.
	struct Rows {
		vector<unique_ptr<Expression>> steps;
		//! Whether all of them are needed.
		bool are_needed = false;
		//! What a partner has to pass on its own so that the row is needed.
		Alternatives partners;
		//! The other conditions for a partner, as marks.
		Alternatives pairs;
		//! What the row has to pass if it has no partner.
		Alternatives without_partner;
	};

	//! The ways to pass a condition. A row has to pass all steps of one of them.
	using Ways = vector<vector<unique_ptr<Expression>>>;

	//! Finds the parts of the join conditions that a mark join can check.
	void FindConditions() {
		for (auto &condition : join.Cast<LogicalComparisonJoin>().conditions) {
			if (condition.IsComparison()) {
				join_conditions.push_back(condition.Copy());
				if (table == 1) {
					join_conditions.back().Swap();
				}
				auto &key = join_conditions.back();
				// DuckDB computes the keys of the first table only if the second one has rows.
				if (key.GetLHS().IsVolatile() || key.GetRHS().IsVolatile() || (table == 1 && CanFail(key.GetRHS())) ||
				    (!IsEquality(key) && CanFail(key.GetLHS())) || !CanCompare(key.GetComparisonType())) {
					join_conditions.pop_back();
					has_all_conditions = false;
				}
				continue;
			}
			vector<unique_ptr<Expression>> parts;
			SplitConjunction(ExpressionType::CONJUNCTION_AND, condition.GetJoinExpression().Copy(), parts);
			for (auto &part : parts) {
				bool reads_partner = ReadsPartner(*part);
				if (part->IsVolatile() || CanFail(*part) || (reads_partner && ReadsRow(*part))) {
					has_all_conditions = false;
				} else {
					(reads_partner ? join_filters : join_steps).push_back(std::move(part));
				}
			}
		}
		can_mark = marks.CanShareRows(join, 1 - table) &&
		           std::any_of(join_conditions.begin(), join_conditions.end(), IsEquality);
	}

	//! Returns whether a mark join can compare the row and a partner in this way.
	bool CanCompare(ExpressionType type) const {
		bool is_range = type != ExpressionType::COMPARE_EQUAL && type != ExpressionType::COMPARE_NOTEQUAL &&
		                type != ExpressionType::COMPARE_DISTINCT_FROM &&
		                type != ExpressionType::COMPARE_NOT_DISTINCT_FROM;
		return !is_range || !marks.IsShownAsSQL();
	}

	bool ReadsPartner(const Expression &expression) const {
		return ReadsColumn(expression, partner_columns);
	}

	//! Returns whether the expression reads the row itself.
	bool ReadsRow(const Expression &expression) const {
		bool reads_row = false;
		VisitColumns(expression, [&](const BoundColumnRefExpression &column) {
			reads_row = reads_row || !partner_columns.count(column.Binding());
		});
		return reads_row;
	}

	void AddPlace(unique_ptr<Expression> place) {
		vector<unique_ptr<Expression>> steps;
		SplitConjunction(ExpressionType::CONJUNCTION_AND, std::move(place), steps);
		vector<unique_ptr<Expression>> own_steps;
		vector<unique_ptr<Expression>> partner_steps;
		for (auto &step : steps) {
			(ReadsPartner(*step) ? partner_steps : own_steps).push_back(std::move(step));
		}
		auto &rows = GetRows(std::move(own_steps));
		Ways ways(1);
		for (auto &step : partner_steps) {
			ways = Combine(std::move(ways), Split(*step, true));
		}
		if (partner_steps.empty() || !can_mark || ways.size() > MOST_PARTNER_MARKS) {
			rows.are_needed = true;
			return;
		}
		for (auto &way : ways) {
			AddWay(rows, std::move(way));
		}
		if (keeps_rows) {
			AddWithoutPartner(rows, partner_steps);
		}
	}

	//! Returns the rows that pass these steps.
	Rows &GetRows(vector<unique_ptr<Expression>> steps) {
		for (auto &rows : needed_rows) {
			if (ExpressionUtil::SetEquals(rows.steps, steps)) {
				return rows;
			}
		}
		needed_rows.emplace_back();
		needed_rows.back().steps = std::move(steps);
		return needed_rows.back();
	}

	//! Splits a condition that must be true, or must not be. Its parts can read one of the tables or compare both.
	Ways Split(const Expression &condition, bool is_true) const {
		if (ReadsPartner(condition) && ReadsRow(condition)) {
			auto type = condition.GetExpressionType();
			auto ways = MakeWays(nullptr);
			if (IsNotTrueTest(condition)) {
				ways = Split(*condition.Cast<BoundCaseExpression>().CaseChecks()[0].when_expr, !is_true);
			} else if (type == ExpressionType::CONJUNCTION_AND || type == ExpressionType::CONJUNCTION_OR) {
				ways = SplitParts(condition, is_true);
			} else if (IsConstantOrNull(condition)) {
				ways = SplitKnownComparison(condition.Cast<BoundFunctionExpression>(), is_true);
			} else if (!is_true && BoundComparisonExpression::IsComparison(condition)) {
				ways = SplitComparison(condition.Cast<BoundFunctionExpression>());
			}
			if (!ways.empty() && ways.size() <= MOST_PARTNER_MARKS) {
				return ways;
			}
		}
		return MakeWays(PassesStep({condition, is_true ? Step::Outcome::IS_TRUE : Step::Outcome::IS_NOT_TRUE}));
	}

	static Ways MakeWays(unique_ptr<Expression> step) {
		Ways ways;
		if (step) {
			ways.emplace_back();
			ways.back().push_back(std::move(step));
		}
		return ways;
	}

	Ways SplitParts(const Expression &condition, bool is_true) const {
		bool needs_all_parts = (condition.GetExpressionType() == ExpressionType::CONJUNCTION_AND) == is_true;
		Ways ways(needs_all_parts ? 1 : 0);
		// The parts of an OR that only read the partner need one mark together.
		Alternatives partner_parts;
		for (auto &part : condition.Cast<BoundConjunctionExpression>().GetChildren()) {
			auto part_ways = Split(*part, is_true);
			if (needs_all_parts) {
				ways = Combine(std::move(ways), part_ways);
			} else if (!ReadsRow(*part)) {
				partner_parts.Add(std::move(part_ways[0]));
			} else {
				std::move(part_ways.begin(), part_ways.end(), std::back_inserter(ways));
			}
		}
		if (!partner_parts.IsFalse()) {
			ways.push_back(partner_parts.Take());
		}
		return ways;
	}

	//! Returns the ways to pass a comparison whose result only depends on NULLs.
	static Ways SplitKnownComparison(const BoundFunctionExpression &comparison, bool is_true) {
		auto &arguments = comparison.GetChildren();
		if (!IsBoolean(*arguments[0], true)) {
			return MakeWays(make_uniq<BoundConstantExpression>(Value::BOOLEAN(!is_true)));
		}
		Ways ways(is_true ? 1 : 0);
		for (idx_t i = 1; i < arguments.size(); i++) {
			auto type = is_true ? ExpressionType::OPERATOR_IS_NOT_NULL : ExpressionType::OPERATOR_IS_NULL;
			if (!is_true) {
				ways.emplace_back();
			}
			ways.back().push_back(MakeOperator(type, LogicalType::BOOLEAN, arguments[i]->Copy()));
		}
		return ways;
	}

	//! Returns the ways in which a comparison can be false or NULL.
	Ways SplitComparison(const BoundFunctionExpression &comparison) const {
		auto type = comparison.GetExpressionType();
		reference<const Expression> row = BoundComparisonExpression::Left(comparison);
		reference<const Expression> partner = BoundComparisonExpression::Right(comparison);
		if (ReadsPartner(row)) {
			std::swap(row, partner);
			type = FlipComparisonExpression(type);
		}
		bool is_equality = type == ExpressionType::COMPARE_EQUAL;
		auto new_type = is_equality ? ExpressionType::COMPARE_DISTINCT_FROM : NegateComparisonExpression(type);
		auto ways = MakeWays(BoundComparisonExpression::Create(new_type, row.get().Copy(), partner.get().Copy()));
		if (type == ExpressionType::COMPARE_DISTINCT_FROM || type == ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
			return ways;
		}
		auto add_null = [&](const Expression &side) {
			ways.emplace_back();
			ways.back().push_back(MakeOperator(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, side.Copy()));
		};
		add_null(row);
		if (!is_equality) {
			add_null(partner);
		}
		return ways;
	}

	//! Returns the ways to pass two conditions.
	static Ways Combine(Ways ways, const Ways &other_ways) {
		Ways result;
		if (ways.size() * other_ways.size() > MOST_PARTNER_MARKS) {
			// More rows pass without the other condition.
			return ways;
		}
		for (auto &way : ways) {
			for (auto &other_way : other_ways) {
				result.emplace_back();
				for (auto &steps : {std::cref(way), std::cref(other_way)}) {
					for (auto &step : steps.get()) {
						result.back().push_back(step->Copy());
					}
				}
			}
		}
		return result;
	}

	//! Adds the rows that are needed for a partner that passes these steps.
	void AddWay(Rows &rows, vector<unique_ptr<Expression>> steps) {
		vector<unique_ptr<Expression>> own_steps;
		vector<unique_ptr<Expression>> filters;
		vector<JoinCondition> conditions;
		for (auto &step : steps) {
			auto truth = GetPartnerTruth(*step);
			if (truth == Truth::NEVER) {
				return;
			}
			if (truth == Truth::ALWAYS) {
				continue;
			}
			if (!ReadsPartner(*step)) {
				own_steps.push_back(std::move(step));
			} else if (!ReadsRow(*step)) {
				filters.push_back(std::move(step));
			} else {
				AddComparison(std::move(step), conditions);
			}
		}
		if (own_steps.empty() && conditions.empty()) {
			rows.partners.Add(std::move(filters));
			return;
		}
		for (auto &step : FindPartner(std::move(filters), std::move(conditions))) {
			own_steps.push_back(std::move(step));
		}
		rows.pairs.Add(std::move(own_steps));
	}

	//! Adds a comparison of the row with a partner. A mark join cannot check other conditions on both, and more rows
	//! pass without them.
	void AddComparison(unique_ptr<Expression> step, vector<JoinCondition> &conditions) const {
		if (!BoundComparisonExpression::IsComparison(*step)) {
			return;
		}
		auto type = step->GetExpressionType();
		auto &comparison = step->Cast<BoundFunctionExpression>();
		auto row = std::move(BoundComparisonExpression::LeftMutable(comparison));
		auto partner = std::move(BoundComparisonExpression::RightMutable(comparison));
		if (ReadsPartner(*row)) {
			std::swap(row, partner);
			type = FlipComparisonExpression(type);
		}
		if (!ReadsPartner(*row) && !ReadsRow(*partner) && CanCompare(type)) {
			conditions.emplace_back(std::move(row), std::move(partner), type);
		}
	}

	//! Adds the rows that are needed if they have no partner. Its columns are NULL then.
	void AddWithoutPartner(Rows &rows, const vector<unique_ptr<Expression>> &partner_steps) const {
		vector<unique_ptr<Expression>> steps;
		for (auto &partner_step : partner_steps) {
			auto step = partner_step->Copy();
			ReplaceColumns(step, [&](const BoundColumnRefExpression &column) {
				return partner_columns.count(column.Binding())
				           ? make_uniq<BoundConstantExpression>(Value(column.GetReturnType()))
				           : column.Copy();
			});
			auto truth = GetTruth(*step);
			if (truth == Truth::NEVER) {
				return;
			}
			if (truth == Truth::UNKNOWN) {
				steps.push_back(std::move(step));
			}
		}
		rows.without_partner.Add(std::move(steps));
	}

	//! Returns what the rows have to pass because of their partners.
	Alternatives FindNeededRows(Rows &rows) {
		auto needed = std::move(rows.pairs);
		bool needs_partners = rows.partners.IsTrue();
		if (rows.are_needed || (needs_partners && (!keeps_rows || rows.without_partner.IsTrue()))) {
			// The join itself leaves out other rows.
			needed.Add({});
			return needed;
		}
		if (!rows.partners.IsFalse()) {
			needed.Add(FindPartner(rows.partners.Take(), {}));
		}
		if (!rows.without_partner.IsFalse()) {
			auto steps = rows.without_partner.Take();
			if (has_all_conditions && !needs_partners) {
				auto has_partner =
				    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, FindPartner({}, {}));
				steps.push_back(
				    BoundComparisonExpression::Create(ExpressionType::COMPARE_DISTINCT_FROM, std::move(has_partner),
				                                      make_uniq<BoundConstantExpression>(Value::BOOLEAN(true))));
			}
			needed.Add(std::move(steps));
		}
		return needed;
	}

	//! Returns the steps for a row with a partner that passes the filters and conditions.
	vector<unique_ptr<Expression>> FindPartner(vector<unique_ptr<Expression>> filters,
	                                           vector<JoinCondition> conditions) {
		for (auto &condition : join_conditions) {
			conditions.push_back(condition.Copy());
		}
		for (auto &filter : join_filters) {
			filters.push_back(filter->Copy());
		}
		vector<unique_ptr<Expression>> steps;
		for (auto &step : join_steps) {
			steps.push_back(step->Copy());
		}
		CompareNulls(conditions, filters, steps);
		Partners partners {join, 1 - table, {}, {}, std::move(filters)};
		vector<unique_ptr<Expression>> keys;
		for (auto &condition : conditions) {
			keys.push_back(std::move(condition.LeftReference()));
			partners.keys.push_back(std::move(condition.RightReference()));
			partners.comparisons.push_back(condition.GetComparisonType());
		}
		steps.push_back(marks.HasPartner(std::move(partners), std::move(keys)));
		return steps;
	}

	//! Lets a mark join compare NULL like other values if it does not only look for equal ones. EXPLAIN (SQL) can then
	//! show it.
	static void CompareNulls(vector<JoinCondition> &conditions, vector<unique_ptr<Expression>> &filters,
	                         vector<unique_ptr<Expression>> &steps) {
		if (std::all_of(conditions.begin(), conditions.end(), [](const JoinCondition &condition) {
			    return condition.GetComparisonType() == ExpressionType::COMPARE_EQUAL;
		    })) {
			return;
		}
		auto add_check = [](vector<unique_ptr<Expression>> &checks, const Expression &value) {
			checks.push_back(MakeOperator(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN, value.Copy()));
		};
		for (auto &condition : conditions) {
			bool is_equality = condition.GetComparisonType() == ExpressionType::COMPARE_EQUAL;
			if (!is_equality && condition.GetComparisonType() != ExpressionType::COMPARE_NOTEQUAL) {
				continue;
			}
			add_check(filters, condition.GetRHS());
			if (!is_equality) {
				add_check(steps, condition.GetLHS());
			}
			auto type = is_equality ? ExpressionType::COMPARE_NOT_DISTINCT_FROM : ExpressionType::COMPARE_DISTINCT_FROM;
			condition =
			    JoinCondition(std::move(condition.LeftReference()), std::move(condition.RightReference()), type);
		}
	}

	enum class Truth : uint8_t { ALWAYS, NEVER, UNKNOWN };

	//! Returns whether each partner passes the step.
	Truth GetPartnerTruth(const Expression &step) const {
		auto type = step.GetExpressionType();
		if ((type == ExpressionType::OPERATOR_IS_NULL || type == ExpressionType::OPERATOR_IS_NOT_NULL) &&
		    ShowsPartner(marks.GetPlan(), join, 1 - table, *step.Cast<BoundOperatorExpression>().GetChildren()[0])) {
			return type == ExpressionType::OPERATOR_IS_NULL ? Truth::NEVER : Truth::ALWAYS;
		}
		return GetTruth(step);
	}

	//! Returns whether the condition is true for all rows or for none, as far as its constants tell.
	Truth GetTruth(const Expression &condition) const {
		if (condition.IsFoldable()) {
			Value value;
			if (!ExpressionExecutor::TryEvaluateScalar(marks.GetContext(), condition, value)) {
				return Truth::UNKNOWN;
			}
			return !value.IsNull() && BooleanValue::Get(value) ? Truth::ALWAYS : Truth::NEVER;
		}
		if (IsNotTrueTest(condition)) {
			auto truth = GetTruth(*condition.Cast<BoundCaseExpression>().CaseChecks()[0].when_expr);
			return truth == Truth::UNKNOWN ? truth : (truth == Truth::NEVER ? Truth::ALWAYS : Truth::NEVER);
		}
		if (IsConstantOrNull(condition)) {
			auto &arguments = condition.Cast<BoundFunctionExpression>().GetChildren();
			bool is_never = !IsBoolean(*arguments[0], true) ||
			                std::any_of(arguments.begin(), arguments.end(),
			                            [&](const unique_ptr<Expression> &argument) { return IsNull(*argument); });
			return is_never ? Truth::NEVER : Truth::UNKNOWN;
		}
		auto type = condition.GetExpressionType();
		if (BoundComparisonExpression::IsComparison(condition) && type != ExpressionType::COMPARE_DISTINCT_FROM &&
		    type != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
			auto &comparison = condition.Cast<BoundFunctionExpression>();
			bool has_null = IsNull(BoundComparisonExpression::Left(comparison)) ||
			                IsNull(BoundComparisonExpression::Right(comparison));
			return has_null ? Truth::NEVER : Truth::UNKNOWN;
		}
		if (type != ExpressionType::CONJUNCTION_AND && type != ExpressionType::CONJUNCTION_OR) {
			return Truth::UNKNOWN;
		}
		// One false part decides about an AND, one true part about an OR.
		auto deciding = type == ExpressionType::CONJUNCTION_AND ? Truth::NEVER : Truth::ALWAYS;
		auto truth = deciding == Truth::NEVER ? Truth::ALWAYS : Truth::NEVER;
		for (auto &part : condition.Cast<BoundConjunctionExpression>().GetChildren()) {
			auto part_truth = GetTruth(*part);
			if (part_truth == deciding) {
				return deciding;
			}
			if (part_truth == Truth::UNKNOWN) {
				truth = Truth::UNKNOWN;
			}
		}
		return truth;
	}

	bool IsNull(const Expression &expression) const {
		Value value;
		return expression.IsFoldable() &&
		       ExpressionExecutor::TryEvaluateScalar(marks.GetContext(), expression, value) && value.IsNull();
	}

	PartnerMarks &marks;
	LogicalOperator &join;
	//! The input of the join that the condition moves to.
	const idx_t table;
	//! Whether the join returns the rows of the table that have no partner.
	const bool keeps_rows;
	column_binding_set_t partner_columns;
	//! The conditions of the join, with the columns of the partner on the right.
	vector<JoinCondition> join_conditions;
	//! The conditions of the join that only read the partner, and those that only read the row.
	vector<unique_ptr<Expression>> join_filters;
	vector<unique_ptr<Expression>> join_steps;
	bool has_all_conditions = true;
	//! Whether new joins can compute marks.
	bool can_mark = false;
	vector<Rows> needed_rows;
};

//! Computes an answer below an operator only for the rows for which the operator reads it. DuckDB computes the columns
//! of a view or common table expression first, so SELECT coalesce(label, ai_label) FROM labeled would pay for every
//! row.
class UnreadAnswers {
public:
	UnreadAnswers(Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	              const vector<reference<LogicalOperator>> &operators_p, column_binding_set_t &model_columns_p,
	              PartnerMarks &marks_p)
	    : binder(binder_p), root(root_p), operators(operators_p), op(operators_p.back()),
	      model_columns(model_columns_p), marks(marks_p) {
	}

	void Skip() {
		if (op.children.size() != 1) {
			return;
		}
		FindAnswers();
		auto unknown = FindTargets(true);
		bool is_known = unknown.empty();
		auto child = op.children[0].get();
		while (!unknown.empty() && op.children[0].get() == child) {
			// Another answer decides who needs this one, or a column from above the projection. Compute this one last.
			ComputeLast(answers[unknown.back()]);
			unknown.pop_back();
		}
		if (op.children[0].get() != child) {
			FindModelColumns(*op.children[0], model_columns);
			FindAnswers();
		}
		if (!is_known) {
			FindTargets(false);
		}
		for (auto &target : targets) {
			auto &projection = target.projection.get();
			marks.FollowTables(target.condition);
			if (CallsModel(projection) && !marks.AddJoins(projection, target.condition)) {
				continue;
			}
			auto &expression = projection.expressions[target.index];
			if (IsComputedIf(*expression, *target.condition)) {
				continue;
			}
			bool is_mark = expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ||
			               IsMark(*expression) || PartnerMarks::NeedsJoin(*target.condition);
			expression = ComputeIf(std::move(target.condition), std::move(expression));
			if (is_mark) {
				expression->SetAlias(NEEDED_ROWS_NAME);
			}
		}
	}

	//! Removes the conditions of columns that projections only hand on, and those that need the partners in a joined
	//! table. They tell which rows of an answer below are needed.
	static void RemoveMarks(LogicalOperator &plan) {
		if (IsProjection(plan)) {
			for (auto &expression : plan.expressions) {
				while (IsMark(*expression)) {
					expression = std::move(expression->Cast<BoundCaseExpression>().CaseChecksMutable()[0].then_expr);
				}
			}
		}
		for (auto &child : plan.children) {
			RemoveMarks(*child);
		}
	}

private:
	//! Starts with a control character, so that no alias in a query is the same.
	static constexpr const char *NEEDED_ROWS_NAME = "\1ai_needed_rows";

	//! An answer that not all rows need.
	struct Answer {
		ColumnBinding column;
		//! The places where the operator reads the answer.
		vector<Place> places;
	};

	//! The column of a projection that can wait, with a condition for the rows that need it.
	struct Target {
		reference<LogicalProjection> projection;
		idx_t index;
		unique_ptr<Expression> condition;
	};

	static bool IsMark(const Expression &expression) {
		return expression.GetExpressionClass() == ExpressionClass::BOUND_CASE &&
		       expression.GetAlias() == NEEDED_ROWS_NAME;
	}

	//! Copies a column of a projection into a condition, without its mark.
	static unique_ptr<Expression> CopyColumn(const Expression &expression) {
		reference<const Expression> column = expression;
		while (IsMark(column)) {
			column = *column.get().Cast<BoundCaseExpression>().CaseChecks()[0].then_expr;
		}
		return column.get().Copy();
	}

	//! Finds the answers that the operator does not read for all rows, in an order in which each can depend on the ones
	//! before.
	void FindAnswers() {
		answers.clear();
		read_columns.clear();
		vector<Answer> new_answers;
		column_binding_map_t<idx_t> positions;
		NeededParts parts(model_columns, [&](NeededParts &, const Expression &expression, const Place &place) {
			if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &column = expression.Cast<BoundColumnRefExpression>().Binding();
				read_columns.insert(column);
				if (model_columns.count(column)) {
					auto entry = positions.emplace(column, new_answers.size());
					if (entry.second) {
						new_answers.push_back({column, {}});
					}
					new_answers[entry.first->second].places.push_back(place);
				}
			}
			return false;
		});
		parts.Visit(operators);
		parts.VisitOutput(operators);

		column_binding_set_t unknown_columns;
		for (auto &answer : new_answers) {
			unknown_columns.insert(answer.column);
		}
		idx_t step_count = 0;
		while (!new_answers.empty() && step_count <= MOST_DECIDING_ANSWERS * MOST_DECIDING_ANSWERS / 2) {
			auto next = std::find_if(new_answers.begin(), new_answers.end(),
			                         [&](const Answer &answer) { return !DependsOn(answer, unknown_columns); });
			if (next == new_answers.end()) {
				// These decide about each other. Compute the one that the operator needs first for more rows.
				next = new_answers.begin();
			}
			unknown_columns.erase(next->column);
			CutPlaces(next->places, unknown_columns);
			JoinPlaces(next->places);
			Answer answer {next->column, {}};
			for (auto &place : FindFirstPlaces(next->places)) {
				answer.places.push_back(place);
				step_count += place.get().size();
			}
			if (!answer.places.back().empty()) {
				answers.push_back(std::move(answer));
			}
			new_answers.erase(next);
		}
	}

	//! Returns whether another one of the columns decides which rows need the answer.
	static bool DependsOn(const Answer &answer, const column_binding_set_t &columns) {
		bool depends = false;
		for (auto &place : answer.places) {
			for (auto &step : place) {
				VisitColumns(step.condition, [&](const BoundColumnRefExpression &column) {
					depends = depends || (columns.count(column.Binding()) > 0 && column.Binding() != answer.column);
				});
			}
		}
		return depends;
	}

	//! Leaves out the steps that are not known when an answer is computed: more rows pass without them. The other steps
	//! can read an earlier answer that not all rows have: the operator then does not need that part of the step for the
	//! other rows.
	static void CutPlaces(vector<Place> &places, const column_binding_set_t &unknown_columns) {
		for (auto &place : places) {
			Place known_steps;
			for (idx_t i = 0; i < place.size(); i++) {
				auto &condition = place[i].condition.get();
				bool is_known =
				    !condition.IsVolatile() && !condition.HasSubquery() && !ReadsColumn(condition, unknown_columns);
				// A step can rely on the ones before it, as 10 / x > 1 does on x <> 0.
				bool can_rely = known_steps.size() == i;
				if (is_known && (can_rely || !CanFail(condition))) {
					known_steps.push_back(place[i]);
				}
			}
			place = std::move(known_steps);
		}
	}

	//! Moves the call behind an answer above all others that the operator reads.
	void ComputeLast(const Answer &answer) {
		auto other_columns = read_columns;
		other_columns.erase(answer.column);
		auto joins = FindJoinsWithoutPartners(answer);
		LateModelCalls(binder, root, operators, op.children[0], true).ComputeAfter(std::move(other_columns), joins);
		for (auto &join : joins) {
			marks.LeaveJoin(*op.children[0], join.first);
		}
	}

	//! Finds the joins below the operator that repeat a row for each partner, but not the rows that need the answer:
	//! these have no partner.
	reference_map_t<LogicalOperator, idx_t> FindJoinsWithoutPartners(const Answer &answer) const {
		reference_map_t<LogicalOperator, idx_t> joins;
		reference<LogicalOperator> plan = *op.children[0];
		while (HandsOnColumns(plan)) {
			auto &children = plan.get().children;
			auto input = std::find_if(children.begin(), children.end(), [&](const unique_ptr<LogicalOperator> &child) {
				auto columns = child->GetColumnBindings();
				return std::find(columns.begin(), columns.end(), answer.column) != columns.end();
			});
			if (input == children.end()) {
				break;
			}
			auto index = NumericCast<idx_t>(input - children.begin());
			if (!GetSource(plan).IsValid()) {
				if (!IsOptimizedJoin(plan) || !HasNoPartner(answer, plan, 1 - index)) {
					break;
				}
				joins.emplace(plan, index);
			}
			plan = **input;
		}
		return joins;
	}

	//! Returns whether all rows that need the answer have no partner in a joined table.
	bool HasNoPartner(const Answer &answer, LogicalOperator &join, idx_t table) const {
		return std::all_of(answer.places.begin(), answer.places.end(), [&](const Place &place) {
			return std::any_of(place.begin(), place.end(), [&](const Step &step) {
				return step.outcome == Step::Outcome::IS_NULL && ShowsPartner(*root, join, table, step.condition);
			});
		});
	}

	//! Finds the columns of projections below that hold the answers. Returns the answers for which a projection cannot
	//! tell which rows need them. If the conditions do not have to be exact, they can also be true for other rows.
	vector<idx_t> FindTargets(bool is_exact) {
		targets.clear();
		vector<idx_t> unknown;
		for (idx_t i = 0; i < answers.size(); i++) {
			unique_ptr<Expression> condition;
			AddPlaces(answers[i].places, answers[i].column, condition);
			if (!FindTargets(*op.children[0], answers[i].column, std::move(condition), is_exact)) {
				unknown.push_back(i);
			}
		}
		return unknown;
	}

	bool FindTargets(LogicalOperator &plan, const ColumnBinding &column, unique_ptr<Expression> condition,
	                 bool is_exact) {
		if (IsProjection(plan)) {
			auto &projection = plan.Cast<LogicalProjection>();
			auto move_part = [&](unique_ptr<Expression> &part) {
				return ReplaceColumns(part, projection.table_index,
				                      [&](idx_t index, const LogicalType &) {
					                      return CopyColumn(*projection.expressions[index]);
				                      }) &&
				       !part->IsVolatile();
			};
			if (!ChangeParts(condition, is_exact, move_part) || IsLarge(*condition)) {
				return false;
			}
			targets.push_back({projection, column.column_index.GetIndex(), std::move(condition)});
			return true;
		}
		if (plan.type == LogicalOperatorType::LOGICAL_UNION && plan.Cast<LogicalSetOperation>().setop_all) {
			auto table_index = plan.Cast<LogicalSetOperation>().table_index;
			bool is_known = true;
			for (auto &child : plan.children) {
				auto bindings = child->GetColumnBindings();
				auto child_condition = condition->Copy();
				auto move_part = [&](unique_ptr<Expression> &part) {
					return ReplaceColumns(part, table_index, [&](idx_t index, const LogicalType &type) {
						return make_uniq<BoundColumnRefExpression>(type, bindings[index]);
					});
				};
				is_known = ChangeParts(child_condition, is_exact, move_part) &&
				           FindTargets(*child, bindings[column.column_index.GetIndex()], std::move(child_condition),
				                       is_exact) &&
				           is_known;
			}
			return is_known;
		}
		// The projection has rows that an operator in between can drop. The condition must not fail for these.
		auto cannot_fail = [](const unique_ptr<Expression> &part) {
			return !CanFail(*part);
		};
		if (!HandsOnColumns(plan) || !ChangeParts(condition, is_exact, cannot_fail) ||
		    !AddReader(plan, column, condition)) {
			return false;
		}
		for (idx_t i = 0; i < plan.children.size(); i++) {
			auto bindings = plan.children[i]->GetColumnBindings();
			if (std::find(bindings.begin(), bindings.end(), column) == bindings.end()) {
				continue;
			}
			marks.RemoveMark(plan, condition);
			if (!is_exact && HasPartners(plan)) {
				if (!ChangeParts(condition, false, cannot_fail)) {
					return false;
				}
				condition = JoinedCondition(marks, plan, i).Move(std::move(condition));
			}
			return condition && FindTargets(*plan.children[i], column, std::move(condition), is_exact);
		}
		return false;
	}

	//! Returns whether the operator joins the rows of both inputs, so that each can have several partners.
	static bool HasPartners(const LogicalOperator &op) {
		if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return false;
		}
		auto join_type = op.Cast<LogicalJoin>().join_type;
		return join_type == JoinType::INNER || join_type == JoinType::LEFT || join_type == JoinType::RIGHT ||
		       join_type == JoinType::OUTER;
	}

	//! Changes each part of a condition for another place in the plan. Leaves out the parts that cannot change unless
	//! the condition has to be exact: it is true for more rows then. Returns false if it cannot be used.
	static bool ChangeParts(unique_ptr<Expression> &condition, bool is_exact,
	                        const std::function<bool(unique_ptr<Expression> &)> &change) {
		vector<unique_ptr<Expression>> places;
		SplitConjunction(ExpressionType::CONJUNCTION_OR, std::move(condition), places);
		for (auto &place : places) {
			vector<unique_ptr<Expression>> parts;
			SplitConjunction(ExpressionType::CONJUNCTION_AND, std::move(place), parts);
			vector<unique_ptr<Expression>> new_parts;
			for (idx_t i = 0; i < parts.size(); i++) {
				// A part can rely on the ones before it, as 10 / x > 1 does on x <> 0.
				bool can_rely = new_parts.size() == i;
				if (change(parts[i]) && (can_rely || !CanFail(*parts[i]))) {
					new_parts.push_back(std::move(parts[i]));
				} else if (is_exact) {
					return false;
				}
			}
			if (new_parts.empty()) {
				return false;
			}
			place = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(new_parts));
		}
		condition = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(places));
		return true;
	}

	//! Extends the condition to the rows that reach one of the places where an operator reads the column.
	static void AddPlaces(const vector<Place> &places, const ColumnBinding &column, unique_ptr<Expression> &condition) {
		vector<unique_ptr<Expression>> conditions;
		if (condition) {
			SplitConjunction(ExpressionType::CONJUNCTION_OR, std::move(condition), conditions);
		}
		for (auto &place : FindFirstPlaces(places)) {
			auto passes = PassesSteps(place);
			// The steps before a later place can read the column too. They only decide about rows that had no earlier
			// place.
			ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
			    passes, [&](BoundColumnRefExpression &read_column, unique_ptr<Expression> &expression) {
				    if (read_column.Binding() == column) {
					    expression = make_uniq<BoundConstantExpression>(Value(read_column.GetReturnType()));
				    }
			    });
			vector<unique_ptr<Expression>> new_conditions;
			SplitConjunction(ExpressionType::CONJUNCTION_OR, std::move(passes), new_conditions);
			for (auto &new_condition : new_conditions) {
				if (std::none_of(conditions.begin(), conditions.end(),
				                 [&](const unique_ptr<Expression> &other) { return other->Equals(*new_condition); })) {
					conditions.push_back(std::move(new_condition));
				}
			}
		}
		condition = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(conditions));
	}

	//! Extends the condition to the rows for which an operator in between reads the column. Returns false if it needs
	//! all.
	bool AddReader(LogicalOperator &reader, const ColumnBinding &column, unique_ptr<Expression> &condition) const {
		vector<Place> places;
		NeededParts parts(model_columns, [&](NeededParts &, const Expression &expression, const Place &place) {
			if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
			    expression.Cast<BoundColumnRefExpression>().Binding() == column) {
				places.push_back(place);
			}
			return false;
		});
		parts.Visit({reader});
		CutPlaces(places, {});
		if (std::any_of(places.begin(), places.end(), [](const Place &place) { return place.empty(); })) {
			return false;
		}
		AddPlaces(places, column, condition);
		return true;
	}

	//! Returns whether the condition is too long to repeat it. Each projection can read a column of the last one twice.
	static bool IsLarge(const Expression &condition) {
		idx_t count = 0;
		std::function<void(const Expression &)> add_parts = [&](const Expression &expression) {
			if (++count < 1000) {
				ExpressionIterator::EnumerateChildren(expression, add_parts);
			}
		};
		add_parts(condition);
		return count >= 1000;
	}

	static bool IsComputedIf(const Expression &expression, const Expression &condition) {
		if (expression.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
			return false;
		}
		auto &case_expression = expression.Cast<BoundCaseExpression>();
		auto &otherwise = case_expression.Else();
		return case_expression.CaseChecks().size() == 1 &&
		       case_expression.CaseChecks()[0].when_expr->Equals(condition) &&
		       otherwise.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
		       otherwise.Cast<BoundConstantExpression>().GetValue().IsNull();
	}

	using ColumnReplacer = std::function<unique_ptr<Expression>(idx_t index, const LogicalType &type)>;

	//! Replaces the columns of a table in an expression. Returns whether it reads no other columns.
	static bool ReplaceColumns(unique_ptr<Expression> &expression, TableIndex table_index,
	                           const ColumnReplacer &replacer) {
		bool can_replace = true;
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &place) {
			    if (column.Binding().table_index == table_index) {
				    place = replacer(column.Binding().column_index.GetIndex(), column.GetReturnType());
			    } else {
				    can_replace = false;
			    }
		    });
		return can_replace;
	}

	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! The operators from the root down to the one that reads the answers.
	const vector<reference<LogicalOperator>> &operators;
	LogicalOperator &op;
	//! The columns below the operator that need a model.
	column_binding_set_t &model_columns;
	PartnerMarks &marks;

	//! The columns that the operator reads.
	column_binding_set_t read_columns;
	vector<Answer> answers;
	vector<Target> targets;
};

//! Moves model calls out of common table expressions that the query reads more than once. DuckDB computes all rows of
//! such a table, so
//! WITH e AS (SELECT *, ai_complete(body) AS summary FROM t)
//! SELECT summary FROM e WHERE created = (SELECT max(created) FROM e)
//! would call the model for every row of t. If only one part of the query reads an answer, that part makes the calls.
class SharedTables {
public:
	SharedTables(Binder &binder_p, unique_ptr<LogicalOperator> &root_p) : binder(binder_p), root(root_p) {
	}

	void MoveCalls() {
		ReadAllColumns(*root);
		FindReadColumns(*root);
		MoveCalls(root);
	}

private:
	//! A reference to a table.
	struct Reader {
		reference<unique_ptr<LogicalOperator>> plan;
		TableIndex table_index;
		//! Whether it is a part of a recursive query, which reads the table again in each step.
		bool is_repeated;
	};

	void MoveCalls(unique_ptr<LogicalOperator> &plan) {
		while (plan->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE && MoveTableCalls(plan)) {
			// The query has taken the place of the table and can start with another one.
		}
		// The readers of a table, and the tables that some of them belong to, come after it.
		for (auto &child : plan->children) {
			MoveCalls(child);
		}
	}

	//! Moves the calls of one table to its readers. Returns whether the plan does not need the table any more.
	bool MoveTableCalls(unique_ptr<LogicalOperator> &plan) {
		auto &table = plan->Cast<LogicalMaterializedCTE>();
		auto &definition = table.children[0];
		if (table.materialize == CTEMaterialize::CTE_MATERIALIZE_ALWAYS || definition->HasSideEffects() ||
		    !PlanCallsModel(*definition)) {
			return false;
		}
		vector<Reader> readers;
		FindReaders(table.children[1], table.table_index, false, readers);
		if (readers.size() == 1 && !readers[0].is_repeated) {
			// DuckDB found out from statistics that it does not need the other references.
			readers[0].plan.get() = LogicalProjection::CreateIdentity(readers[0].table_index, std::move(definition));
			plan = std::move(table.children[1]);
			return true;
		}
		auto rest = definition.get();
		vector<reference<LogicalOperator>> parents {table};
		LateModelCalls(binder, root, parents, definition, true).ComputeAfter(FindSharedColumns(*definition, readers));
		if (definition.get() != rest) {
			SplitTable(table, *rest, readers);
		}
		return false;
	}

	static void FindReaders(unique_ptr<LogicalOperator> &plan, TableIndex cte_index, bool is_repeated,
	                        vector<Reader> &readers) {
		if (IsReference(*plan, cte_index)) {
			readers.push_back({plan, plan->Cast<LogicalCTERef>().table_index, is_repeated});
		}
		bool is_recursive = plan->type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		for (idx_t i = 0; i < plan->children.size(); i++) {
			FindReaders(plan->children[i], cte_index, is_repeated || (is_recursive && i == 1), readers);
		}
	}

	//! Finds the columns that the query needs, from the last operator down. A projection can also hand on others:
	//! DuckDB adds one that compresses the columns of a group, for example.
	void FindReadColumns(LogicalOperator &op) {
		auto read_columns_of = [&](const Expression &expression) {
			VisitColumns(expression,
			             [&](const BoundColumnRefExpression &column) { read_columns.insert(column.Binding()); });
		};
		if (IsProjection(op)) {
			for (idx_t i = 0; i < op.expressions.size(); i++) {
				if (IsRead(op.Cast<LogicalProjection>().table_index, i)) {
					read_columns_of(*op.expressions[i]);
				}
			}
		} else {
			LogicalOperatorVisitor::EnumerateExpressions(
			    op, [&](const unique_ptr<Expression> *expression) { read_columns_of(**expression); });
		}
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &reference = op.Cast<LogicalCTERef>();
			references[reference.cte_index].push_back(reference.table_index);
			return;
		}
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			FindReadColumns(*op.children[1]);
			auto columns = op.children[0]->GetColumnBindings();
			for (auto &table_index : references[op.Cast<LogicalMaterializedCTE>().table_index]) {
				for (idx_t i = 0; i < columns.size(); i++) {
					if (IsRead(table_index, i)) {
						read_columns.insert(columns[i]);
					}
				}
			}
			FindReadColumns(*op.children[0]);
			return;
		}
		bool names_columns =
		    IsProjection(op) || op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || HandsOnColumns(op);
		for (auto &child : op.children) {
			if (!names_columns) {
				// UNION ALL, for example, finds the columns by their position.
				ReadAllColumns(*child);
			}
			FindReadColumns(*child);
		}
	}

	void ReadAllColumns(LogicalOperator &op) {
		auto columns = op.GetColumnBindings();
		read_columns.insert(columns.begin(), columns.end());
	}

	bool IsRead(TableIndex table_index, idx_t column_index) const {
		return read_columns.count(ColumnBinding(table_index, ProjectionIndex(column_index))) > 0;
	}

	//! Finds the columns of the table, and those that its projections compute them from, that several readers need.
	column_binding_set_t FindSharedColumns(LogicalOperator &definition, const vector<Reader> &readers) const {
		const auto several = readers.size();
		column_binding_map_t<idx_t> column_readers;
		auto add_reader = [&](const ColumnBinding &column, idx_t reader) {
			auto &column_reader = column_readers.emplace(column, reader).first->second;
			if (column_reader != reader) {
				column_reader = several;
			}
		};
		auto columns = definition.GetColumnBindings();
		for (idx_t reader = 0; reader < readers.size(); reader++) {
			for (idx_t i = 0; i < columns.size(); i++) {
				if (IsRead(readers[reader].table_index, i)) {
					add_reader(columns[i], readers[reader].is_repeated ? several : reader);
				}
			}
		}
		reference<LogicalOperator> op = definition;
		for (auto source = FindSource(op); source.IsValid(); source = FindSource(op)) {
			for (idx_t i = 0; IsProjection(op) && i < op.get().expressions.size(); i++) {
				ColumnBinding column(op.get().Cast<LogicalProjection>().table_index, ProjectionIndex(i));
				auto entry = column_readers.find(column);
				if (entry != column_readers.end()) {
					auto reader = entry->second;
					VisitColumns(*op.get().expressions[i],
					             [&](const BoundColumnRefExpression &input) { add_reader(input.Binding(), reader); });
				}
			}
			op = *op.get().children[source.GetIndex()];
		}
		column_binding_set_t shared_columns;
		for (auto &entry : column_readers) {
			if (entry.second == several) {
				shared_columns.insert(entry.first);
			}
		}
		return shared_columns;
	}

	//! Returns the child whose rows and columns the operator hands on or, for a projection, computes others from.
	static optional_idx FindSource(const LogicalOperator &op) {
		return IsProjection(op) ? optional_idx(0) : GetSource(op);
	}

	//! Splits a table into the calls, which are in projections above the rest, and this rest. Each reader gets the
	//! calls that it needs.
	void SplitTable(LogicalMaterializedCTE &table, const LogicalOperator &rest, const vector<Reader> &readers) {
		auto calls = std::move(table.children[0]);
		vector<reference<LogicalProjection>> projections;
		for (reference<LogicalOperator> op = *calls; &op.get() != &rest; op = *op.get().children[0]) {
			projections.push_back(op.get().Cast<LogicalProjection>());
		}
		auto &first = projections.back().get();
		vector<unique_ptr<Expression>> columns;
		column_binding_map_t<ProjectionIndex> places;
		for (auto &expression : first.expressions) {
			VisitColumns(*expression, [&](const BoundColumnRefExpression &column) {
				if (!places.count(column.Binding())) {
					places.emplace(column.Binding(), ColumnBinding::PushExpression(columns, column.Copy()));
				}
			});
		}
		if (columns.empty()) {
			// The rows still need a column.
			columns.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
		auto definition = make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(columns));
		SetCardinality(*definition, rest);
		definition->children.push_back(std::move(first.children[0]));
		definition->ResolveOperatorTypes();
		table.column_count = definition->types.size();
		table.children[0] = std::move(definition);
		for (auto &reader : readers) {
			reader.plan.get() = MakeCalls(table, projections, places, reader);
		}
	}

	//! Returns the projections with the calls for one reader. The columns that it does not need are NULL.
	unique_ptr<LogicalOperator> MakeCalls(const LogicalMaterializedCTE &table,
	                                      const vector<reference<LogicalProjection>> &projections,
	                                      const column_binding_map_t<ProjectionIndex> &places, const Reader &reader) {
		column_binding_set_t needed_columns;
		auto &last = projections.front().get();
		for (idx_t i = 0; i < last.expressions.size(); i++) {
			if (IsRead(reader.table_index, i)) {
				needed_columns.emplace(last.table_index, ProjectionIndex(i));
			}
		}
		for (auto &projection : projections) {
			for (idx_t i = 0; i < projection.get().expressions.size(); i++) {
				if (needed_columns.count(ColumnBinding(projection.get().table_index, ProjectionIndex(i)))) {
					VisitColumns(*projection.get().expressions[i], [&](const BoundColumnRefExpression &column) {
						needed_columns.insert(column.Binding());
					});
				}
			}
		}

		auto plan = MakeReference(binder.GenerateTableIndex(), table.table_index, table.children[0]->types);
		SetCardinality(*plan, *reader.plan.get());
		auto bindings = plan->GetColumnBindings();
		column_binding_map_t<ColumnBinding> new_columns;
		for (auto &place : places) {
			new_columns.emplace(place.first, bindings[place.second.GetIndex()]);
		}
		for (idx_t i = projections.size(); i-- > 0;) {
			auto &projection = projections[i].get();
			// The query finds the last columns where the old reference had them.
			auto table_index = i == 0 ? reader.table_index : binder.GenerateTableIndex();
			auto copy = make_uniq<LogicalProjection>(table_index, vector<unique_ptr<Expression>>());
			for (auto &expression : projection.expressions) {
				ColumnBinding column(projection.table_index, ProjectionIndex(copy->expressions.size()));
				new_columns.emplace(column, ColumnBinding(table_index, column.column_index));
				copy->expressions.push_back(needed_columns.count(column) ? CopyExpression(*expression, new_columns)
				                                                         : make_uniq<BoundConstantExpression>(
				                                                               Value(expression->GetReturnType())));
			}
			SetCardinality(*copy, *plan);
			copy->children.push_back(std::move(plan));
			plan = std::move(copy);
		}
		return plan;
	}

	static unique_ptr<Expression> CopyExpression(const Expression &expression,
	                                             const column_binding_map_t<ColumnBinding> &new_columns) {
		auto copy = expression.Copy();
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    copy, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &) {
			    column.BindingMutable() = new_columns.at(column.Binding());
		    });
		return copy;
	}

	static void SetCardinality(LogicalOperator &op, const LogicalOperator &other) {
		if (other.has_estimated_cardinality) {
			op.SetEstimatedCardinality(other.estimated_cardinality);
		}
	}

	Binder &binder;
	//! The whole query.
	unique_ptr<LogicalOperator> &root;
	//! The columns that the query needs.
	column_binding_set_t read_columns;
	//! The table indexes of all references to each common table expression.
	unordered_map<TableIndex, vector<TableIndex>> references;
};

//! One thread reads this many rows of a table in about a second.
constexpr idx_t MOST_ROWS_PER_THREAD = 10000000;

//! Counts the rows that have reached a LIMIT.
class RowCounter {
public:
	explicit RowCounter(idx_t needed_rows_p) : needed_rows(needed_rows_p) {
	}

	void Reset() {
		rows = 0;
	}

	void Add(idx_t count) {
		rows += count;
	}

	bool HasEnough() const {
		return rows >= needed_rows;
	}

private:
	const idx_t needed_rows;
	std::atomic<idx_t> rows {0};
};

class RowBlocksState : public OperatorState {
public:
	explicit RowBlocksState(idx_t block_size_p) : block_size(block_size_p) {
	}

	idx_t block_size;
	//! The rows of the current chunk that the operators above have seen.
	idx_t position = 0;
};

//! An operator that hands on rows of its input without a copy.
class PhysicalRowOperator : public PhysicalOperator {
public:
	PhysicalRowOperator(PhysicalPlan &physical_plan, vector<LogicalType> types, idx_t estimated_cardinality)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality) {
	}

	void InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const override {
		chunk.Initialize(allocator, types, vector<bool>(types.size(), false));
	}
};

class LogicalRowOperator : public LogicalExtensionOperator {
public:
	explicit LogicalRowOperator(unique_ptr<LogicalOperator> child) {
		if (child->has_estimated_cardinality) {
			SetEstimatedCardinality(child->estimated_cardinality);
		}
		children.push_back(std::move(child));
	}

	vector<ColumnBinding> GetColumnBindings() override {
		return children[0]->GetColumnBindings();
	}

	//! EXPLAIN (SQL) shows the query without this operator, which does not change the result.
	LogicalPlanSQLExportResult ToSQL(LogicalPlanSQLExportContext &export_context,
	                                 const LogicalPlanVerificationPath &path) override {
		return export_context.Export(*children[0], path);
	}

	string GetExtensionName() const override {
		return "ai";
	}

	bool SupportSerialization() const override {
		return false;
	}

protected:
	void ResolveTypes() override {
		types = children[0]->types;
	}
};

constexpr const char *ROW_BLOCKS_NAME = "AI_ROW_BLOCKS";

//! Hands on its rows in small blocks that double in size. WHERE ai_filter(...) LIMIT 5 then stops after the first
//! blocks with 5 matches, while DuckDB passes 2,048 rows at once to a filter.
class PhysicalRowBlocks : public PhysicalRowOperator {
public:
	PhysicalRowBlocks(PhysicalPlan &physical_plan, vector<LogicalType> types, idx_t first_block_p, bool is_parallel_p,
	                  shared_ptr<RowCounter> counter_p, idx_t estimated_cardinality)
	    : PhysicalRowOperator(physical_plan, std::move(types), estimated_cardinality), first_block(first_block_p),
	      is_parallel(is_parallel_p), counter(std::move(counter_p)) {
	}

	string GetName() const override {
		return ROW_BLOCKS_NAME;
	}

	bool ParallelOperator() const override {
		return is_parallel;
	}

	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &) const override {
		return make_uniq<RowBlocksState>(first_block);
	}

	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &state_p) const override {
		if (counter && counter->HasEnough()) {
			return OperatorResultType::FINISHED;
		}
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
	//! Whether several threads may read rows, which start at different places of a table.
	bool is_parallel;
	//! Tells when the LIMIT has enough rows, if DuckDB does not notice it.
	shared_ptr<RowCounter> counter;
};

class LogicalRowBlocks : public LogicalRowOperator {
public:
	LogicalRowBlocks(unique_ptr<LogicalOperator> child, idx_t first_block_p, bool is_parallel_p)
	    : LogicalRowOperator(std::move(child)), first_block(first_block_p), is_parallel(is_parallel_p) {
	}

	PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &blocks = planner.Make<PhysicalRowBlocks>(types, first_block, is_parallel, counter, estimated_cardinality);
		blocks.children.push_back(child);
		return blocks;
	}

	string GetName() const override {
		return ROW_BLOCKS_NAME;
	}

	const idx_t first_block;
	const bool is_parallel;
	shared_ptr<RowCounter> counter;
};

constexpr const char *ROW_COUNT_NAME = "AI_ROW_COUNT";

//! Counts the rows for a LIMIT that reads several tables. DuckDB reads one after the other and takes enough rows from
//! each of them, although the LIMIT may not need the next one anymore.
class PhysicalRowCount : public PhysicalRowOperator {
public:
	PhysicalRowCount(PhysicalPlan &physical_plan, vector<LogicalType> types, shared_ptr<RowCounter> counter_p,
	                 idx_t estimated_cardinality)
	    : PhysicalRowOperator(physical_plan, std::move(types), estimated_cardinality), counter(std::move(counter_p)) {
	}

	string GetName() const override {
		return ROW_COUNT_NAME;
	}

	bool ParallelOperator() const override {
		return true;
	}

	//! DuckDB calls this each time that the query starts.
	unique_ptr<GlobalOperatorState> GetGlobalOperatorState(ClientContext &context) const override {
		counter->Reset();
		return PhysicalRowOperator::GetGlobalOperatorState(context);
	}

	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &) const override {
		counter->Add(input.size());
		chunk.Reference(input);
		return OperatorResultType::NEED_MORE_INPUT;
	}

private:
	shared_ptr<RowCounter> counter;
};

class LogicalRowCount : public LogicalRowOperator {
public:
	LogicalRowCount(unique_ptr<LogicalOperator> child, shared_ptr<RowCounter> counter_p)
	    : LogicalRowOperator(std::move(child)), counter(std::move(counter_p)) {
	}

	PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &count = planner.Make<PhysicalRowCount>(types, counter, estimated_cardinality);
		count.children.push_back(child);
		return count;
	}

	string GetName() const override {
		return ROW_COUNT_NAME;
	}

private:
	shared_ptr<RowCounter> counter;
};

//! Lets operators that call a model see their rows in blocks if a LIMIT can end the query early.
class LimitedModelCalls {
public:
	LimitedModelCalls(ClientContext &context_p, LogicalLimit &limit_p) : context(context_p), limit(limit_p) {
	}

	void Apply() {
		auto rows = GetNeededRows(limit);
		if (!rows.IsValid()) {
			return;
		}
		needed_rows = rows.GetIndex();
		AddBlocks(*limit.children[0]);
		bool can_count = reads_several_tables && limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE &&
		                 limit.offset_val.Type() != LimitNodeType::EXPRESSION_VALUE;
		for (auto &block : blocks) {
			// The LIMIT takes the first rows of a table, and a thread can find later ones before them.
			can_count = can_count && !block.get().is_parallel;
		}
		if (blocks.empty() || !can_count) {
			return;
		}
		auto counter = make_shared_ptr<RowCounter>(needed_rows);
		for (auto &block : blocks) {
			block.get().counter = counter;
		}
		limit.children[0] = make_uniq<LogicalRowCount>(std::move(limit.children[0]), std::move(counter));
	}

private:
	//! Adds blocks below the lowest operator that calls a model. Returns whether there is one.
	bool AddBlocks(LogicalOperator &op) {
		idx_t input_count = 0;
		idx_t block_count = 0;
		for (idx_t i = 0; i < op.children.size(); i++) {
			if (StreamsInput(op, i)) {
				input_count++;
				block_count += AddBlocks(*op.children[i]);
			}
		}
		bool has_unmatched_rows = IsJoin(op) && PropagatesBuildSide(op.Cast<LogicalJoin>().join_type);
		reads_several_tables = reads_several_tables || input_count > 1 || has_unmatched_rows;
		if (block_count == input_count && input_count > 0) {
			return true;
		}
		if (input_count == 0 || !CallsModel(op)) {
			return false;
		}
		auto &rows = op.children[0];
		auto row_count = rows->EstimateCardinality(context);
		auto first_block = MinValue<idx_t>(MaxValue(needed_rows, SMALLEST_BLOCK), STANDARD_VECTOR_SIZE);
		if (first_block < STANDARD_VECTOR_SIZE || needed_rows < row_count) {
			// Each thread of DuckDB reads another part of a table and pays for enough rows of its own, but the LIMIT
			// takes those of the first part. More threads only help to find the few rows of a large table that pass
			// other conditions.
			auto table_rows = GetTableRows(*rows);
			bool is_parallel = table_rows > MOST_ROWS_PER_THREAD && row_count < table_rows;
			auto row_blocks = make_uniq<LogicalRowBlocks>(std::move(rows), first_block, is_parallel);
			blocks.push_back(*row_blocks);
			rows = std::move(row_blocks);
		}
		return true;
	}

	//! Returns how many rows the tables have that DuckDB still reads while the operator hands on its first rows.
	idx_t GetTableRows(LogicalOperator &op) {
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			return op.Cast<LogicalGet>().EstimateSourceCardinality(context);
		}
		idx_t rows = 0;
		for (idx_t i = 0; i < op.children.size(); i++) {
			if (StreamsInput(op, i)) {
				rows += GetTableRows(*op.children[i]);
			}
		}
		return rows;
	}

	ClientContext &context;
	LogicalLimit &limit;
	idx_t needed_rows = 0;
	//! Whether DuckDB reads one input after the other for the LIMIT.
	bool reads_several_tables = false;
	vector<reference<LogicalRowBlocks>> blocks;
};

void LimitModelCalls(ClientContext &context, LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		LimitedModelCalls(context, op.Cast<LogicalLimit>()).Apply();
	}
	for (auto &child : op.children) {
		LimitModelCalls(context, *child);
	}
}

//! Returns the input whose rows the operator hands on one after the other in the same order.
optional_idx GetOrderedInput(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_UNNEST:
		return 0;
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		return 1;
	default:
		return optional_idx();
	}
}

//! Returns the value of a column that only a sort reads, such as the one of ORDER BY random(), or nullptr if the query
//! also needs it for something else. The operator above the sort is reader.
unique_ptr<Expression> GetHiddenColumn(LogicalOperator &op, const BoundColumnRefExpression &column,
                                       optional_ptr<LogicalOperator> reader) {
	if (!IsProjection(op) || !reader || !IsProjection(*reader)) {
		return nullptr;
	}
	bool is_read = false;
	LogicalOperatorVisitor::EnumerateExpressions(*reader, [&](unique_ptr<Expression> *expression) {
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
		    **expression,
		    [&](const BoundColumnRefExpression &other) { is_read = is_read || other.Binding() == column.Binding(); });
	});
	auto &value = *op.expressions[column.Binding().column_index.GetIndex()];
	return is_read || CallsModel(value) ? nullptr : value.Copy();
}

//! Sorts the rows below the last operator of a plan that calls a model, if the sort key needs no model. Returns whether
//! the plan hands on its rows in this order now. The operator above the old sort is reader.
bool SortBeforeCalls(const vector<BoundOrderByNode> &orders, LogicalOperator &plan,
                     optional_ptr<LogicalOperator> reader) {
	vector<reference<LogicalOperator>> operators;
	idx_t count = 0;
	reference<LogicalOperator> op = plan;
	for (auto input = GetOrderedInput(op); input.IsValid(); input = GetOrderedInput(op)) {
		operators.push_back(op);
		if (CallsModel(op.get())) {
			count = operators.size();
		}
		op = *op.get().children[input.GetIndex()];
	}
	if (count == 0) {
		return false;
	}
	vector<BoundOrderByNode> new_orders;
	for (auto &order : orders) {
		auto key = order.expression->Copy();
		bool can_move = !CanFail(*key);
		for (idx_t i = 0; can_move && i < count; i++) {
			auto input = GetOrderedInput(operators[i]).GetIndex();
			can_move = ReplaceColumns(key, [&](const BoundColumnRefExpression &column) {
				auto input_column = GetInputColumn(operators[i], input, column);
				return input_column || i > 0 ? std::move(input_column) : GetHiddenColumn(operators[i], column, reader);
			});
		}
		if (can_move && CanFail(*key)) {
			// The sort also reads the rows that the model rejects, where created_at::TIMESTAMP can fail. For the
			// others, the projection above still computes it.
			can_move = !key->IsVolatile();
			key = Try(std::move(key));
		}
		if (!can_move) {
			return false;
		}
		new_orders.emplace_back(order.type, order.null_order, std::move(key));
	}
	auto &caller = operators[count - 1].get();
	auto &rows = caller.children[GetOrderedInput(caller).GetIndex()];
	auto sort = make_uniq<LogicalOrder>(std::move(new_orders));
	if (rows->has_estimated_cardinality) {
		sort->SetEstimatedCardinality(rows->estimated_cardinality);
	}
	sort->children.push_back(std::move(rows));
	rows = std::move(sort);
	return true;
}

//! Sorts rows before a model decides which of them a LIMIT gets. DuckDB sorts last, so
//! WHERE ai_filter(body, ...) ORDER BY created_at DESC LIMIT 10 would pay for every row. In the right order, the query
//! can stop after the first 10 rows that pass.
void SortBeforeCalls(unique_ptr<LogicalOperator> &plan, optional_ptr<LogicalOperator> reader = nullptr) {
	for (auto &child : plan->children) {
		SortBeforeCalls(child, plan.get());
	}
	if (plan->type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &top = plan->Cast<LogicalTopN>();
		if (!SortBeforeCalls(top.orders, *top.children[0], reader)) {
			return;
		}
		auto limit = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(NumericCast<int64_t>(top.limit)),
		                                     BoundLimitNode::ConstantValue(NumericCast<int64_t>(top.offset)));
		limit->unpruned_offset = top.unpruned_offset;
		if (top.has_estimated_cardinality) {
			limit->SetEstimatedCardinality(top.estimated_cardinality);
		}
		limit->children.push_back(std::move(top.children[0]));
		plan = std::move(limit);
		return;
	}
	// DuckDB keeps both operators for a large or computed LIMIT.
	if (plan->type != LogicalOperatorType::LOGICAL_LIMIT || !GetNeededRows(plan->Cast<LogicalLimit>()).IsValid()) {
		return;
	}
	reference<unique_ptr<LogicalOperator>> input = plan->children[0];
	reader = plan.get();
	while (IsProjection(*input.get())) {
		reader = input.get().get();
		input = input.get()->children[0];
	}
	if (input.get()->type != LogicalOperatorType::LOGICAL_ORDER_BY) {
		return;
	}
	auto &sort = input.get()->Cast<LogicalOrder>();
	// Without a projection above it, the sort decides which columns the query has.
	bool hides_columns = !sort.projection_map.empty() && &input.get() == &plan->children[0];
	if (!hides_columns && SortBeforeCalls(sort.orders, *sort.children[0], reader)) {
		input.get() = std::move(sort.children[0]);
	}
}

//! Copies the parts of an AND or OR that can be checked before those that call a model. Returns nullptr without such
//! parts.
unique_ptr<Expression> GetFirstParts(ExpressionType type, const vector<unique_ptr<Expression>> &parts) {
	vector<unique_ptr<Expression>> first_parts;
	for (auto &part : parts) {
		if (!part->IsVolatile() && !part->HasSubquery()) {
			first_parts.push_back(part->Copy());
		}
	}
	return first_parts.empty() ? nullptr : BoundConjunctionExpression::Create(type, std::move(first_parts));
}

void AddShortcuts(unique_ptr<Expression> &expression, bool is_condition);

//! Calls the model only for the rows that pass the FILTER of an aggregate, and checks the FILTER as DuckDB checks a
//! WHERE.
void AddFilterShortcuts(Expression &aggregate, unique_ptr<Expression> &filter) {
	auto filtered_parts = GetFilteredParts(aggregate);
	vector<unique_ptr<Expression>> conditions;
	SplitConjunction(ExpressionType::CONJUNCTION_AND, std::move(filter), conditions);
	std::stable_partition(conditions.begin(), conditions.end(),
	                      [](const unique_ptr<Expression> &condition) { return !CallsModel(*condition); });
	auto first_conditions = GetFirstParts(ExpressionType::CONJUNCTION_AND, conditions);
	ExpressionIterator::EnumerateChildren(aggregate, [&](unique_ptr<Expression> &part) {
		bool is_filtered = filtered_parts.count(*part) > 0;
		AddShortcuts(part, false);
		if (is_filtered && first_conditions && CallsModel(*part)) {
			part = ComputeIf(first_conditions->Copy(), std::move(part));
		}
	});
	filter = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(conditions));
	AddShortcuts(filter, true);
	if (filter->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION && CallsModel(*filter)) {
		filter =
		    make_uniq<BoundCaseExpression>(std::move(filter), make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)),
		                                   make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)));
	}
}

//! Skips the model calls that cannot change the result of an AND or OR. In a SELECT, DuckDB computes both parts of
//! paid AND ai_filter(body, ...), so this becomes CASE WHEN NOT paid THEN false ELSE paid AND ai_filter(body, ...) END.
void AddShortcuts(unique_ptr<Expression> &expression, bool is_condition) {
	if (!CallsModel(*expression)) {
		return;
	}
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_CASE) {
		auto &case_expression = expression->Cast<BoundCaseExpression>();
		for (auto &check : case_expression.CaseChecksMutable()) {
			AddShortcuts(check.when_expr, true);
			AddShortcuts(check.then_expr, false);
		}
		AddShortcuts(case_expression.ElseMutable(), false);
		return;
	}
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
		auto &aggregate = expression->Cast<BoundAggregateExpression>();
		if (aggregate.GetFilter()) {
			AddFilterShortcuts(aggregate, aggregate.GetFilterMutable());
			return;
		}
	}
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_WINDOW) {
		auto &window = expression->Cast<BoundWindowExpression>();
		if (window.Filter()) {
			AddFilterShortcuts(window, window.FilterMutable());
			return;
		}
	}
	bool is_conjunction = expression->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION;
	ExpressionIterator::EnumerateChildren(
	    *expression, [&](unique_ptr<Expression> &child) { AddShortcuts(child, is_conjunction && is_condition); });
	if (!is_conjunction || is_condition) {
		return;
	}
	auto type = expression->GetExpressionType();
	auto check = GetFirstParts(type, expression->Cast<BoundConjunctionExpression>().GetChildren());
	if (!check) {
		return;
	}
	bool is_or = type == ExpressionType::CONJUNCTION_OR;
	if (!is_or) {
		auto fails = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_NOT, LogicalType::BOOLEAN);
		fails->GetChildrenMutable().push_back(std::move(check));
		check = std::move(fails);
	}
	expression = make_uniq<BoundCaseExpression>(
	    std::move(check), make_uniq<BoundConstantExpression>(Value::BOOLEAN(is_or)), std::move(expression));
}

//! Does that before DuckDB's optimizer for count(DISTINCT ai_complete(body)) FILTER (WHERE paid). It would look for the
//! different answers of all rows first.
void AddDistinctShortcuts(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		for (auto &expression : op.expressions) {
			auto &aggregate = expression->Cast<BoundAggregateExpression>();
			if (aggregate.IsDistinct() && aggregate.GetFilter() && CallsModel(aggregate)) {
				AddFilterShortcuts(aggregate, aggregate.GetFilterMutable());
			}
		}
	}
	for (auto &child : op.children) {
		AddDistinctShortcuts(*child);
	}
}

void AddShortcuts(LogicalOperator &op) {
	if (!IsOptimizedJoin(op)) {
		LogicalOperatorVisitor::EnumerateExpressions(
		    op, [&](unique_ptr<Expression> *expression) { AddShortcuts(*expression, IsFilter(op)); });
	}
	for (auto &child : op.children) {
		AddShortcuts(*child);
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

//! Calls the model once for all copies of a call, and only for the rows that need the answer.
void SaveModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, vector<reference<LogicalOperator>> &parents,
                    LogicalOperator &op, column_binding_set_t &model_columns, optional_ptr<PartnerMarks> marks) {
	bool optimized = marks != nullptr;
	parents.push_back(op);
	bool can_share = CanShareModelCalls(op, optimized) && !HasSubquery(op);
	if (can_share) {
		SortConditions(op, model_columns);
		if (CallsModel(op)) {
			SharedModelCalls(binder, root, parents, model_columns, optimized).Apply();
		}
	}
	if (optimized && (can_share || op.type == LogicalOperatorType::LOGICAL_MERGE_INTO)) {
		UnreadAnswers(binder, root, parents, model_columns, *marks).Skip();
	}
	for (auto &child : op.children) {
		SaveModelCalls(binder, root, parents, *child, model_columns, marks);
	}
	parents.pop_back();
}

//! Joins can mark the rows that need an answer if DuckDB's optimizer is done with the plan.
void SaveModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, optional_ptr<PartnerMarks> marks) {
	vector<reference<LogicalOperator>> parents;
	column_binding_set_t model_columns;
	FindModelColumns(*root, model_columns);
	SaveModelCalls(binder, root, parents, *root, model_columns, marks);
}

void SortConditions(LogicalOperator &plan) {
	SortConditions(plan, {});
	for (auto &child : plan.children) {
		SortConditions(*child);
	}
}

//! Returns whether the expression has a function with which DuckDB compresses the columns of a sort, join or group.
bool CompressesColumn(const Expression &expression) {
	bool compresses =
	    expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	    StringUtil::StartsWith(expression.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName(),
	                           "__internal_compress");
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { compresses = compresses || CompressesColumn(child); });
	return compresses;
}

//! Returns whether EXPLAIN (SQL) shows a plan with compressed columns. DuckDB can write it as SQL only without the
//! operators of the extension, which hand on these columns in places where DuckDB itself never does.
bool ShowsCompressedColumns(const LogicalOperator &plan) {
	if (plan.type != LogicalOperatorType::LOGICAL_EXPLAIN ||
	    plan.Cast<LogicalExplain>().explain_type != ExplainType::EXPLAIN_SQL) {
		return false;
	}
	return HasOperator(plan, [](const LogicalOperator &op) {
		return std::any_of(op.expressions.begin(), op.expressions.end(),
		                   [](const unique_ptr<Expression> &expression) { return CompressesColumn(*expression); });
	});
}

//! Finds the join of a MERGE INTO with its target. Joins with the subqueries of its actions can be above it.
optional_ptr<LogicalOperator> FindTargetJoin(LogicalOperator &rows, const Expression &row_id) {
	reference<LogicalOperator> op = *rows.children[0];
	while (true) {
		bool is_join = op.get().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		               op.get().type == LogicalOperatorType::LOGICAL_ANY_JOIN;
		if (is_join && op.get().Cast<LogicalJoin>().join_type == JoinType::LEFT &&
		    IsRowId(rows, *op.get().children[1], row_id)) {
			return op.get();
		}
		auto source = GetSource(op);
		if (!source.IsValid()) {
			return nullptr;
		}
		op = *op.get().children[source.GetIndex()];
	}
}

//! Leaves out the rows that are in the target of a MERGE INTO already if it only adds new ones. DuckDB joins them with
//! the target and ignores them later. Without them, the source needs no answers for these rows.
void DropMatchedRows(LogicalOperator &plan) {
	for (auto &child : plan.children) {
		DropMatchedRows(*child);
	}
	if (plan.type != LogicalOperatorType::LOGICAL_MERGE_INTO) {
		return;
	}
	auto &merge = plan.Cast<LogicalMergeInto>();
	auto &rows = *merge.children[0];
	if (merge.actions.size() > 1 || !merge.actions.count(MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET)) {
		return;
	}
	auto join = FindTargetJoin(rows, *rows.expressions[merge.row_id_start]);
	if (!join) {
		return;
	}
	join->Cast<LogicalJoin>().join_type = JoinType::ANTI;
	for (idx_t i = merge.row_id_start; i < rows.expressions.size(); i++) {
		rows.expressions[i] = make_uniq<BoundConstantExpression>(Value(rows.expressions[i]->GetReturnType()));
	}
}

//! Runs before DuckDB plans correlated subqueries and before its optimizer, which replace some of the operators that
//! drop rows. An optimizer extension that runs before the optimizer would switch a part of it off.
void AfterBinding(PlannerExtensionInput &input, BoundStatement &statement) {
	if (statement.plan) {
		if (PlanCallsModel(*statement.plan)) {
			InlineTables(statement.plan, false);
			DropMatchedRows(*statement.plan);
		}
		RepeatedModelCalls(input.context).Replace(*statement.plan);
		if (!Optimizer::OptimizerDisabled(input.context, OptimizerType::CTE_INLINING) &&
		    !Optimizer::OptimizerDisabled(input.context, OptimizerType::EXTENSION)) {
			SubqueryTables(input.binder, statement.plan).MoveOut();
		}
		SaveModelCalls(input.binder, statement.plan, nullptr);
		MoveModelCalls(input.binder, statement.plan, false);
		ClearChecked(*statement.plan);
		AddDistinctShortcuts(*statement.plan);
	}
}

//! Runs after DuckDB's optimizer, which puts common table expressions in their place.
void AfterOptimizing(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (!PlanCallsModel(*plan)) {
		return;
	}
	unordered_set<TableIndex> read_tables;
	RemoveUnreadTables(plan, read_tables);
	if (ShowsCompressedColumns(*plan)) {
		return;
	}
	SharedTables(input.optimizer.binder, plan).MoveCalls();
	column_binding_set_t model_columns;
	SplitJoins(plan, model_columns);
	MoveModelCalls(input.optimizer.binder, plan, true);
	bool can_share_rows =
	    !HasOperator(*plan, [&](const LogicalOperator &op) { return IsLargeRangeJoin(input.context, op); });
	NeededRows(input.context, input.optimizer.binder, plan, can_share_rows).Apply();
	MoveJoinCalls(input.context, input.optimizer.binder, plan, plan, can_share_rows, false, 0);
	PartnerMarks marks(input.context, input.optimizer.binder, plan, can_share_rows);
	SaveModelCalls(input.optimizer.binder, plan, marks);
	UnreadAnswers::RemoveMarks(*plan);
	MoveModelCalls(input.optimizer.binder, plan, true);
	SortConditions(*plan);
	ClearChecked(*plan);
	AddShortcuts(*plan);
	SortBeforeCalls(plan);
	if (!HasLaterRules(input.context)) {
		LimitModelCalls(input.context, *plan);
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
