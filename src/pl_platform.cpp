#include "pl_platform.hpp"

#include "pl_error.hpp"
#include "pl_marks.hpp"

#include "duckdb/common/exception.hpp"

namespace plducksql {

namespace {

class PlatformWalk : public PlVisitor {
public:
	explicit PlatformWalk(const shared_ptr<PlPlatform> &platform) : platform(platform) {
	}

	//! The node that is looked at, for an error that names no place
	QueryLocation location;

	void VisitNode(PlNode &node) override {
		location = node.location;
		platform->CheckNode(node);
		PlVisitor::VisitNode(node);
	}
	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		platform->CheckStatement(statement);
	}
	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		platform->CheckExpression(expression);
	}
	void VisitType(LogicalType &type) override {
		platform->CheckType(type);
	}
	void VisitDynamicSql(PlDynamicSql &dynamic) override {
		PlVisitor::VisitDynamicSql(dynamic);
		dynamic.platform = platform;
	}

private:
	const shared_ptr<PlPlatform> &platform;
};

} // namespace

void CheckPlBlock(PlBlock &block, const string &body, const shared_ptr<PlPlatform> &platform,
                  const PlSignature &signature) {
	if (!platform) {
		throw InternalException("plducksql: a check without a platform");
	}
	MarkPlNames(block, body, signature);
	PlatformWalk walk(platform);
	ErrorData error;
	try {
		walk.VisitNode(block);
	} catch (std::exception &ex) {
		error = ErrorAtPlace(ex, walk.location, body, signature.name);
	}
	if (error.HasError()) {
		error.Throw();
	}
}

} // namespace plducksql
