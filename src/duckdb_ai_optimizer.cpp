// Changes query plans so that fewer rows cost a model call. The results stay the same.

#include "duckdb_ai_optimizer.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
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
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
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

//! Returns whether the operator has a subquery that DuckDB did not plan yet. It can read any column below.
bool HasSubquery(const LogicalOperator &op) {
	bool has_subquery = false;
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
		has_subquery = has_subquery || (*expression)->HasSubquery();
	});
	return has_subquery;
}

//! Returns whether the operator leaves out rows of its first input and hands on the others with their columns.
bool DropsRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_SAMPLE:
		return true;
	case LogicalOperatorType::LOGICAL_FILTER:
		// A filter without conditions only selects columns.
		return !op.expressions.empty();
	case LogicalOperatorType::LOGICAL_DISTINCT:
		return op.Cast<LogicalDistinct>().distinct_type == DistinctType::DISTINCT_ON;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto join_type = op.Cast<LogicalComparisonJoin>().join_type;
		return join_type == JoinType::SEMI || join_type == JoinType::ANTI;
	}
	default:
		return false;
	}
}

//! Returns whether the operator hands on rows of its first input, each at most once. It can add columns.
bool HandsOnRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_WINDOW:
		return true;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		return DropsRows(op) || op.Cast<LogicalComparisonJoin>().join_type == JoinType::MARK;
	default:
		return DropsRows(op);
	}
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

//! Finds the columns of a plan that the operators above it read, from the last operator up. Returns false if they can
//! read any column.
bool FindUsedColumns(const vector<reference<LogicalOperator>> &operators, column_binding_set_t &used_columns) {
	for (idx_t i = operators.size(); i-- > 0;) {
		auto &op = operators[i].get();
		// Operators above a projection or an aggregate only see the columns that these compute.
		bool has_own_columns = IsProjection(op) || op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		bool hands_on_columns = HandsOnRows(op) || op.type == LogicalOperatorType::LOGICAL_UNNEST;
		if (HasSubquery(op) || op.HasProjectionMap() || (!has_own_columns && !hands_on_columns)) {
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
//! SELECT ai_complete(body) FROM t ORDER BY created LIMIT 10 would call the model for every row of t.
class LateModelCalls {
public:
	LateModelCalls(Binder &binder_p, unique_ptr<LogicalOperator> &root_p,
	               const vector<reference<LogicalOperator>> &parents_p, unique_ptr<LogicalOperator> &plan_p)
	    : binder(binder_p), root(root_p), parents(parents_p), plan(plan_p) {
	}

	void Apply() {
		FindOperators();
		FindRequiredColumns();
		FindLateColumns();
		FindOutput();
		if (std::none_of(output.begin(), output.end(),
		                 [&](const OutputColumn &column) { return late_columns.count(column.binding); })) {
			return;
		}
		RemoveLateColumns();
		AddLateColumns();
	}

private:
	struct OutputColumn {
		ColumnBinding binding;
		LogicalType type;
	};

	//! The late columns of one projection.
	struct LateColumns {
		vector<ColumnBinding> columns;
		vector<unique_ptr<Expression>> expressions;
	};

	//! Finds the operators from the one that drops rows down to the last projection that calls a model.
	void FindOperators() {
		idx_t count = 0;
		reference<LogicalOperator> op = *plan;
		while ((IsProjection(op) || HandsOnRows(op)) && !HasSubquery(op)) {
			operators.push_back(op);
			if (IsProjection(op) && CallsModel(op.get())) {
				count = operators.size();
			}
			op = *op.get().children[0];
		}
		while (operators.size() > count) {
			operators.pop_back();
		}
	}

	//! Finds the columns that the operators read themselves, such as a sort key, and what these are computed from.
	void FindRequiredColumns() {
		ColumnVisitor require = [&](const BoundColumnRefExpression &column) {
			required_columns.insert(column.Binding());
		};
		for (auto &op : operators) {
			if (!IsProjection(op)) {
				LogicalOperatorVisitor::EnumerateExpressions(
				    op.get(), [&](unique_ptr<Expression> *expression) { VisitColumns(**expression, require); });
				continue;
			}
			auto &projection = op.get().Cast<LogicalProjection>();
			for (idx_t i = 0; i < projection.expressions.size(); i++) {
				if (required_columns.count(ColumnBinding(projection.table_index, ProjectionIndex(i)))) {
					VisitColumns(*projection.expressions[i], require);
				}
			}
		}
	}

	//! Finds the other columns that call a model or read the answer of a late column.
	void FindLateColumns() {
		for (idx_t op_index = operators.size(); op_index-- > 0;) {
			if (!IsProjection(operators[op_index])) {
				continue;
			}
			auto &projection = operators[op_index].get().Cast<LogicalProjection>();
			for (idx_t i = 0; i < projection.expressions.size(); i++) {
				ColumnBinding column(projection.table_index, ProjectionIndex(i));
				bool late_column = CallsModel(*projection.expressions[i]);
				VisitColumns(*projection.expressions[i], [&](const BoundColumnRefExpression &input) {
					late_column = late_column || late_columns.count(input.Binding());
				});
				if (late_column && !required_columns.count(column)) {
					late_columns.insert(column);
				}
			}
		}
	}

	//! Finds the columns that the new plan needs. It leaves out the columns that nothing reads: DuckDB turns a mark
	//! join into a semi join, for example, if no other operator has the mark.
	void FindOutput() {
		if (late_columns.empty()) {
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

	//! Takes the late columns out of the operators, which hand on the inputs of these columns instead.
	void RemoveLateColumns() {
		for (idx_t op_index = operators.size(); op_index-- > 0;) {
			auto &op = operators[op_index].get();
			if (IsProjection(op)) {
				RebuildProjection(op.Cast<LogicalProjection>());
				continue;
			}
			LogicalOperatorVisitor::EnumerateExpressions(
			    op, [&](unique_ptr<Expression> *expression) { UpdateColumns(*expression); });
			auto projection_map = LogicalOperatorVisitor::GetProjectionMap(op, 0);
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
		late.emplace_back();
		for (idx_t i = 0; i < projection.expressions.size(); i++) {
			ColumnBinding column(old_index, ProjectionIndex(i));
			auto &expression = projection.expressions[i];
			if (late_columns.count(column)) {
				VisitColumns(*expression, [&](const BoundColumnRefExpression &input) { AddInput(input); });
				late.back().columns.push_back(column);
				late.back().expressions.push_back(std::move(expression));
				continue;
			}
			UpdateColumns(expression);
			auto index = ColumnBinding::PushExpression(expressions, std::move(expression));
			new_columns.emplace(column, ColumnBinding(projection.table_index, index));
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

	//! Remembers a column that a late column reads.
	void AddInput(const BoundColumnRefExpression &input) {
		if (late_columns.count(input.Binding())) {
			return;
		}
		// The columns of the operator below the last projection and of windows keep their place.
		columns.emplace(input.Binding(), input.Binding());
		inputs.push_back(input.Copy());
	}

	//! Computes the late columns from the rows that are left.
	void AddLateColumns() {
		for (auto &column : output) {
			if (!late_columns.count(column.binding)) {
				columns.emplace(column.binding, column.binding);
			}
		}
		// A late column can read those of the projections below its own.
		for (idx_t i = 0; i + 1 < late.size(); i++) {
			AddColumns(late[i]);
		}

		auto &top = late.back();
		vector<unique_ptr<Expression>> expressions;
		for (auto &column : output) {
			auto entry = std::find(top.columns.begin(), top.columns.end(), column.binding);
			if (entry == top.columns.end()) {
				expressions.push_back(make_uniq<BoundColumnRefExpression>(column.type, columns.at(column.binding)));
				continue;
			}
			auto &expression = top.expressions[NumericCast<idx_t>(entry - top.columns.begin())];
			UpdateColumns(expression);
			expressions.push_back(std::move(expression));
		}
		auto table_index = binder.GenerateTableIndex();
		AddProjection(table_index, std::move(expressions));

		CorrelatedColumnBindingReplacer replacer;
		for (idx_t i = 0; i < output.size(); i++) {
			replacer.replacement_bindings.emplace_back(output[i].binding,
			                                           ColumnBinding(table_index, ProjectionIndex(i)));
		}
		replacer.stop_operator = *plan;
		replacer.VisitOperator(*root);
	}

	//! Computes late columns next to the columns that are still needed.
	void AddColumns(LateColumns &added) {
		if (added.columns.empty()) {
			return;
		}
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
		AddProjection(table_index, std::move(expressions));
	}

	void AddProjection(TableIndex table_index, vector<unique_ptr<Expression>> expressions) {
		auto projection = make_uniq<LogicalProjection>(table_index, std::move(expressions));
		if (plan->has_estimated_cardinality) {
			projection->SetEstimatedCardinality(plan->estimated_cardinality);
		}
		projection->children.push_back(std::move(plan));
		plan = std::move(projection);
	}

	//! Lets the expression read its columns from their new places.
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

	vector<reference<LogicalOperator>> operators;
	vector<OutputColumn> output;
	column_binding_set_t required_columns;
	column_binding_set_t late_columns;
	//! The late columns of each projection, from the lowest projection up.
	vector<LateColumns> late;
	//! The columns that the late columns read.
	vector<unique_ptr<Expression>> inputs;
	//! The new place of each old column.
	column_binding_map_t<ColumnBinding> columns;
};

void MoveModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root, vector<reference<LogicalOperator>> &parents,
                    unique_ptr<LogicalOperator> &plan) {
	if (DropsRows(*plan)) {
		LateModelCalls(binder, root, parents, plan).Apply();
	}
	parents.push_back(*plan);
	for (auto &child : plan->children) {
		MoveModelCalls(binder, root, parents, child);
	}
	parents.pop_back();
}

void MoveModelCalls(Binder &binder, unique_ptr<LogicalOperator> &root) {
	vector<reference<LogicalOperator>> parents;
	MoveModelCalls(binder, root, parents, root);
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

//! The model sees at least this many rows at once, so that several requests can run at the same time.
constexpr idx_t SMALLEST_BLOCK = 16;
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

//! Returns whether DuckDB passes rows through the operator while it still reads the first input.
bool StreamsRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return true;
	case LogicalOperatorType::LOGICAL_UNION:
		return op.Cast<LogicalSetOperation>().setop_all;
	default:
		return false;
	}
}

//! Lets the lowest operator that calls a model see its rows in blocks. Returns whether there is one.
bool AddRowBlocks(LogicalOperator &op, idx_t first_block) {
	if (!StreamsRows(op)) {
		return false;
	}
	bool has_blocks = AddRowBlocks(*op.children[0], first_block);
	if (op.type == LogicalOperatorType::LOGICAL_UNION) {
		for (idx_t i = 1; i < op.children.size(); i++) {
			has_blocks = AddRowBlocks(*op.children[i], first_block) && has_blocks;
		}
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
		auto &limit = op.Cast<LogicalLimit>();
		idx_t rows = 0;
		for (auto value : {&limit.limit_val, &limit.offset_val}) {
			if (value->Type() == LimitNodeType::CONSTANT_VALUE) {
				rows += MinValue<idx_t>(value->GetConstantValue(), STANDARD_VECTOR_SIZE);
			}
		}
		bool needs_all_rows = limit.limit_val.Type() == LimitNodeType::CONSTANT_PERCENTAGE ||
		                      limit.limit_val.Type() == LimitNodeType::EXPRESSION_PERCENTAGE;
		if (!needs_all_rows && rows < STANDARD_VECTOR_SIZE) {
			AddRowBlocks(*op.children[0], MaxValue(rows, SMALLEST_BLOCK));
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
		RepeatedModelCalls(input.context).Replace(*statement.plan);
		ShareModelCalls(input.binder, statement.plan, false);
		MoveModelCalls(input.binder, statement.plan);
	}
}

//! Runs after DuckDB's optimizer, which puts common table expressions in their place.
void AfterOptimizing(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	ShareModelCalls(input.optimizer.binder, plan, true);
	MoveModelCalls(input.optimizer.binder, plan);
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
