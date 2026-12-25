// Changes query plans so that fewer rows cost a model call. The results stay the same.

#include "duckdb_ai_optimizer.hpp"

#include "duckdb.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include <algorithm>

namespace duckdb {
namespace duckdb_ai {

namespace {

//! Returns whether the expression sends a request to a model for each row. Local functions such as ai_count_tokens()
//! are not volatile.
bool CallsModel(const Expression &expression) {
	bool calls_model = false;
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &call = expression.Cast<BoundFunctionExpression>();
		auto &function = call.Function();
		if (function.HasBindLambdaCallback() && call.BindInfo()) {
			// list_transform(parts, lambda part: ai_complete(part))
			auto lambda = call.BindInfo()->Cast<LambdaFunctionData>().GetLambdaExpression();
			calls_model = lambda && CallsModel(*lambda);
		}
		calls_model = calls_model || (function.GetStability() == FunctionStability::VOLATILE &&
		                              StringUtil::StartsWith(function.GetName().GetIdentifierName(), "ai_"));
	}
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { calls_model = calls_model || CallsModel(child); });
	return calls_model;
}

bool CallsModel(const LogicalOperator &op) {
	return std::any_of(op.expressions.begin(), op.expressions.end(),
	                   [](const unique_ptr<Expression> &expression) { return CallsModel(*expression); });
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
	using ColumnVisitor = std::function<void(const BoundColumnRefExpression &column)>;

	struct OutputColumn {
		ColumnBinding binding;
		LogicalType type;
	};

	//! The late columns of one projection.
	struct LateColumns {
		vector<ColumnBinding> columns;
		vector<unique_ptr<Expression>> expressions;
	};

	static void VisitColumns(const Expression &expression, const ColumnVisitor &visitor) {
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(expression,
		                                                              [&](const BoundColumnRefExpression &column) {
			                                                              // Skip the columns that a correlated subquery
			                                                              // reads from the query around it.
			                                                              if (column.Depth() == 0) {
				                                                              visitor(column);
			                                                              }
		                                                              });
	}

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

	//! Finds the columns that the operators above read. Returns false if they can read any column.
	bool FindUsedColumns(column_binding_set_t &used_columns) const {
		for (idx_t i = parents.size(); i-- > 0;) {
			auto &op = parents[i].get();
			// Operators above a projection or an aggregate only see the columns that these compute.
			bool has_own_columns = IsProjection(op) || op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
			if (HasSubquery(op) || op.HasProjectionMap() || (!has_own_columns && !HandsOnRows(op))) {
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

	//! Finds the columns that the new plan needs. It leaves out the columns that nothing reads: DuckDB turns a mark
	//! join into a semi join, for example, if no other operator has the mark.
	void FindOutput() {
		if (late_columns.empty()) {
			return;
		}
		column_binding_set_t used_columns;
		bool knows_used_columns = FindUsedColumns(used_columns);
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
void SortConditions(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
		std::stable_partition(op.expressions.begin(), op.expressions.end(),
		                      [](const unique_ptr<Expression> &condition) { return !CallsModel(*condition); });
	}
	for (auto &child : op.children) {
		SortConditions(*child);
	}
}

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

//! Runs before DuckDB plans correlated subqueries and before its optimizer, which replace some of the operators that
//! drop rows. An optimizer extension that runs before the optimizer would switch a part of it off.
void AfterBinding(PlannerExtensionInput &input, BoundStatement &statement) {
	if (statement.plan) {
		MoveModelCalls(input.binder, statement.plan);
	}
}

//! Runs after DuckDB's optimizer, which puts common table expressions in their place.
void AfterOptimizing(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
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
