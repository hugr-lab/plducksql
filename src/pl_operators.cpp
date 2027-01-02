#include "pl_operators.hpp"

#include "pl_executor.hpp"
#include "pl_marks.hpp"
#include "pl_threads.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parallel/meta_pipeline.hpp"
#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner_extension.hpp"

namespace plducksql {

namespace {

constexpr const char *DO_FUNCTION = "plducksql_do";

string NodeName(PlPlanType type) {
	return "PL_" + StringUtil::Replace(PlPlanNode(type, QueryLocation()).TypeName(), " ", "_");
}

string NodeText(const PlPlanNode &node) {
	return WithoutMarks(node.ToString());
}

InsertionOrderPreservingMap<string> TextToParams(const string &text) {
	InsertionOrderPreservingMap<string> result;
	if (!text.empty()) {
		result["Step"] = text;
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Physical nodes
//===--------------------------------------------------------------------===//
class PhysicalPlNode : public PhysicalPl {
public:
	PhysicalPlNode(PhysicalPlan &plan, unique_ptr<PlPlanNode> node_p, string text)
	    : PhysicalPl(plan, PlNodeKind::STEP), plan_type(node_p->type), text(std::move(text)), node(std::move(node_p)) {
	}

	PlPlanType plan_type;
	//! Only when the plan is shown
	string text;
	//! Until the root makes its program
	unique_ptr<PlPlanNode> node;

public:
	string GetName() const override {
		return NodeName(plan_type);
	}
	InsertionOrderPreservingMap<string> ParamsToString() const override {
		return TextToParams(text);
	}
};

//! The only one that DuckDB runs: what is below became the steps of its program
class PhysicalPlRoot : public PhysicalPl {
public:
	PhysicalPlRoot(PhysicalPlan &plan, string name) : PhysicalPl(plan, PlNodeKind::ROOT), name(std::move(name)) {
	}

	const string name;
	unique_ptr<PlProgram> program;

public:
	string GetName() const override {
		return name;
	}
	bool IsSource() const override {
		return true;
	}
	vector<const_reference<PhysicalOperator>> GetSources() const override {
		return {*this};
	}
	void BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) override {
		meta_pipeline.GetState().SetPipelineSource(current, *this);
	}

protected:
	//! The whole block in one call, on one thread. No rows
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &, OperatorSourceInput &) const override {
		PlExecutor(context.client, *program, 1).Run();
		return SourceResultType::FINISHED;
	}
};

PhysicalOperator &CreateChild(ClientContext &context, PhysicalPlanGenerator &planner, LogicalOperator &child) {
	auto pl = GetPl(child);
	if (!pl || pl->kind == PlNodeKind::ROOT) {
		throw NotImplementedException("an optimizer put the operator %s into the plan of a body, which takes only "
		                              "steps of one. SET %s = false keeps optimizers out of it",
		                              child.GetName(), PL_OPTIMIZER_SETTING);
	}
	return pl->CreatePlan(context, planner);
}

//! Puts the tree together again
unique_ptr<PlPlanNode> TakeNode(PhysicalOperator &op) {
	unique_ptr<PlPlanNode> node;
	if (op.Cast<PhysicalPl>().kind == PlNodeKind::FOREIGN) {
		auto &step = op.Cast<PhysicalPlStep>();
		node = make_uniq<PlPlanNode>(PlPlanType::FOREIGN, step.location);
		node->foreign = step;
	} else {
		node = std::move(op.Cast<PhysicalPlNode>().node);
	}
	for (auto &child : op.children) {
		node->children.push_back(TakeNode(child.get()));
	}
	return node;
}

//===--------------------------------------------------------------------===//
// The table function -> nodes
//===--------------------------------------------------------------------===//
struct DoInfo : public TableFunctionInfo {
	string body;
	//! For the nodes ..
	unique_ptr<PlPlanNode> plan;
	//! .. or this, when no optimizer may see them
	unique_ptr<PlProgram> program;
};

struct DoBindData : public TableFunctionData {
	explicit DoBindData(shared_ptr<TableFunctionInfo> info) : info(std::move(info)) {
	}
	shared_ptr<TableFunctionInfo> info;
};

unique_ptr<FunctionData> BindDo(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                vector<Identifier> &names) {
	// a statement has a column even when it returns nothing
	names = {Identifier("Success")};
	return_types = {LogicalType::BOOLEAN};
	return make_uniq<DoBindData>(input.table_function.function_info);
}

void RunDo(ClientContext &context, TableFunctionInput &input, DataChunk &) {
	auto &info = input.bind_data->Cast<DoBindData>().info->Cast<DoInfo>();
	if (!info.program) {
		throw InternalException("plducksql: a DO was bound without DuckDB's planner");
	}
	PlExecutor(context, *info.program, 1).Run();
}

unique_ptr<LogicalOperator> MakeNode(Binder &binder, unique_ptr<PlPlanNode> node, bool is_shown) {
	auto children = std::move(node->children);
	node->children.clear();
	auto result = make_uniq<LogicalPlNode>(binder.GenerateTableIndex(), std::move(node));
	result->is_shown = is_shown;
	for (auto &child : children) {
		result->children.push_back(MakeNode(binder, std::move(child), is_shown));
	}
	return std::move(result);
}

//! Returns whether there was a DO
bool ReplaceDo(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &plan, bool is_shown) {
	if (plan->type != LogicalOperatorType::LOGICAL_GET) {
		return false;
	}
	auto &function = plan->Cast<LogicalGet>().function;
	if (function.GetName() != Identifier(DO_FUNCTION) || !function.function_info) {
		return false;
	}
	auto &info = function.function_info->Cast<DoInfo>();
	if (!info.plan) {
		return false;
	}
	is_shown = is_shown || ClientConfig::GetConfig(context).enable_profiler;
	auto root = make_uniq<LogicalPlRoot>(plan->Cast<LogicalGet>().table_index, info.body);
	root->is_shown = is_shown;
	root->children.push_back(MakeNode(binder, std::move(info.plan), is_shown));
	root->ResolveOperatorTypes();
	plan = std::move(root);
	return true;
}

void PostBind(PlannerExtensionInput &input, BoundStatement &statement) {
	if (!statement.plan) {
		return;
	}
	if (statement.plan->type != LogicalOperatorType::LOGICAL_EXPLAIN) {
		ReplaceDo(input.context, input.binder, statement.plan, false);
		return;
	}
	auto &explain = statement.plan->Cast<LogicalExplain>();
	if (ReplaceDo(input.context, input.binder, explain.children[0], true) && !explain.logical_plan_unopt.empty()) {
		// DuckDB has made it of the table function
		explain.logical_plan_unopt = explain.children[0]->ToString(input.context, explain.format);
	}
}

} // namespace

//===--------------------------------------------------------------------===//
// Logical nodes
//===--------------------------------------------------------------------===//
string LogicalPl::GetExtensionName() const {
	return PL_EXTENSION_NAME;
}

vector<ColumnBinding> LogicalPl::GetColumnBindings() {
	return {ColumnBinding(index, ProjectionIndex(0))};
}

void LogicalPl::ResolveTypes() {
	types = {LogicalType::BOOLEAN};
}

string LogicalPlNode::GetName() const {
	return NodeName(node->type);
}

InsertionOrderPreservingMap<string> LogicalPlNode::ParamsToString() const {
	return TextToParams(NodeText(*node));
}

optional_ptr<LogicalPl> GetPl(LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR ||
	    op.Cast<LogicalExtensionOperator>().GetExtensionName() != PL_EXTENSION_NAME) {
		return nullptr;
	}
	return op.Cast<LogicalPl>();
}

optional_ptr<const LogicalPl> GetPl(const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR ||
	    op.Cast<LogicalExtensionOperator>().GetExtensionName() != PL_EXTENSION_NAME) {
		return nullptr;
	}
	return op.Cast<LogicalPl>();
}

optional_ptr<LogicalPlRoot> FindPlRoot(LogicalOperator &plan) {
	if (plan.type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		return FindPlRoot(*plan.children[0]);
	}
	auto pl = GetPl(plan);
	if (!pl || pl->kind != PlNodeKind::ROOT) {
		return nullptr;
	}
	return pl->Cast<LogicalPlRoot>();
}

PhysicalPl::PhysicalPl(PhysicalPlan &plan, PlNodeKind kind)
    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, {LogicalType::BOOLEAN}, 0), kind(kind) {
}

PhysicalOperator &LogicalPlStep::CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) {
	auto &result = MakeStep(context, planner);
	result.location = location;
	for (auto &child : children) {
		result.children.push_back(CreateChild(context, planner, *child));
	}
	return result;
}

PhysicalOperator &LogicalPlNode::CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) {
	auto text = is_shown ? NodeText(*node) : string();
	auto &result = planner.Make<PhysicalPlNode>(std::move(node), std::move(text));
	for (auto &child : children) {
		result.children.push_back(CreateChild(context, planner, *child));
	}
	return result;
}

string LogicalPlRoot::GetName() const {
	return signature.is_procedure                        ? "PL_PROCEDURE"
	       : signature.returns || signature.returns_rows ? "PL_FUNCTION"
	       : signature.is_text                           ? "PL_TEXT"
	                                                     : "PL_DO";
}

PhysicalOperator &LogicalPlRoot::CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) {
	auto &result = planner.Make<PhysicalPlRoot>(GetName()).Cast<PhysicalPlRoot>();
	auto &block = CreateChild(context, planner, *children[0]);
	result.children.push_back(block);
	auto plan = TakeNode(block);
	result.program = CompilePlPlan(context, *plan, body, signature);
	return result;
}

static bool HasNodes(ClientContext &context) {
	Value setting;
	return !context.TryGetCurrentSetting(Identifier(PL_OPTIMIZER_SETTING), setting) || setting.IsNull() ||
	       BooleanValue::Get(setting);
}

//! Whether anybody but this extension looks at plans
static bool HasRewriters(ClientContext &context) {
	if (!Settings::Get<EnableOptimizerSetting>(context) ||
	    Optimizer::OptimizerDisabled(context, OptimizerType::EXTENSION)) {
		return false;
	}
	for (auto &extension : OptimizerExtension::Iterate(context)) {
		if (!IsPlThreads(extension)) {
			return true;
		}
	}
	return false;
}

//! What DuckDB's optimizer does for a statement, without its own part: that has nothing to do here
static void Rewrite(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &plan) {
	Optimizer optimizer(binder, context);
	for (auto &extension : OptimizerExtension::Iterate(context)) {
		if (extension.pre_optimize_function) {
			OptimizerExtensionInput input {context, optimizer, extension.optimizer_info.get()};
			extension.pre_optimize_function(input, plan);
		}
	}
	for (auto &extension : OptimizerExtension::Iterate(context)) {
		if (extension.optimize_function) {
			OptimizerExtensionInput input {context, optimizer, extension.optimizer_info.get()};
			extension.optimize_function(input, plan);
		}
	}
}

unique_ptr<PlProgram> CompilePlBody(ClientContext &context, unique_ptr<PlBlock> block, const string &body,
                                    const PlSignature &signature) {
	if (!HasNodes(context) || !HasRewriters(context)) {
		// the same program, without the way over the nodes
		return CompilePlBlock(context, std::move(block), body, signature);
	}
	MarkPlNames(*block, body, signature);
	auto binder = Binder::CreateBinder(context);
	auto root = make_uniq<LogicalPlRoot>(binder->GenerateTableIndex(), body, signature);
	root->children.push_back(MakeNode(*binder, BuildPlPlan(std::move(block)), false));
	root->ResolveOperatorTypes();
	unique_ptr<LogicalOperator> plan = std::move(root);
	Rewrite(context, *binder, plan);
	auto pl = GetPl(*plan);
	if (!pl || pl->kind != PlNodeKind::ROOT) {
		throw NotImplementedException("an optimizer put the operator %s above a body. SET %s = false keeps optimizers "
		                              "out of it",
		                              plan->GetName(), PL_OPTIMIZER_SETTING);
	}
	shared_ptr<PhysicalPlan> nodes = PhysicalPlanGenerator(context).Plan(std::move(plan));
	reference<PhysicalOperator> top(nodes->Root());
	while (top.get().type != PhysicalOperatorType::EXTENSION) {
		// a check of vectors that DuckDB's own tests can switch on
		top = top.get().children[0];
	}
	auto program = std::move(top.get().Cast<PhysicalPlRoot>().program);
	program->nodes = std::move(nodes);
	return program;
}

ParserExtensionPlanResult PlanPlBlock(ClientContext &context, unique_ptr<PlBlock> block, const string &body) {
	auto info = make_shared_ptr<DoInfo>();
	ParserExtensionPlanResult result;
	if (!HasNodes(context)) {
		info->program = CompilePlBlock(context, std::move(block), body);
		result.modified_databases = info->program->properties.modified_databases;
	} else {
		MarkPlNames(*block, body);
		info->body = body;
		info->plan = BuildPlPlan(std::move(block));
	}
	result.function = TableFunction(DO_FUNCTION, {}, RunDo, BindDo);
	result.function.function_info = std::move(info);
	return result;
}

void RegisterPlOperators(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	PlannerExtension extension;
	extension.post_bind_function = PostBind;
	PlannerExtension::Register(config, std::move(extension));
	config.AddExtensionOption(
	    Identifier(PL_OPTIMIZER_SETTING),
	    "Whether the steps of a plducksql body are nodes of DuckDB's plan, which optimizers may rewrite",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true));
}

} // namespace plducksql
