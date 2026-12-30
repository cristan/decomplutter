#include "pch.h"
#include "SourceExpressions.h"
#include <algorithm>
#include <cstdlib>

namespace source {

namespace {

Expression constantOf(decltype(Expression::constant) value) {
	return { Expression::Kind::Constant, "", std::move(value) };
}

Expression numberOf(const SyntaxNode& node) {
	std::string digits(node.Text());
	std::erase(digits, '_');
	if (node.Is("decimal_floating_point_literal"))
		return constantOf(std::strtod(digits.c_str(), nullptr));
	return constantOf((int64_t)std::stoull(digits, nullptr, node.Is("hex_integer_literal") ? 16 : 10));
}

// Such as `ui.Image` for `ui.Image<T>`.
Expression classNameOf(const SyntaxNode& type) {
	Expression cls;
	const auto names = type.Is("type_identifier") ? std::vector{ type } : type.Children("type_identifier");
	for (const auto& name : names)
		cls = cls.kind == Expression::Kind::Unsupported ? nameOf(name.Text()) : memberOf(std::move(cls), std::string(name.Text()));
	return cls;
}

Expression constructorCallOf(const SyntaxNode& node) {
	const auto constructor = node.Field("constructor");
	auto cls = classNameOf(node.Field("type"));
	return callOf(constructor ? memberOf(std::move(cls), std::string(constructor.Text())) : std::move(cls), node.Field("arguments"));
}

Expression listOf(const SyntaxNode& node) {
	Expression list{ Expression::Kind::List };
	bool isInList = false;
	for (const auto& child : node.Children()) {
		if (child.Is("["))
			isInList = true;
		else if (isInList && !child.Is(",") && !child.Is("]"))
			list.parts.push_back(expressionOf(child));
	}
	return list;
}

Expression binaryOf(const SyntaxNode& node) {
	const auto children = node.Children();
	auto expression = expressionOf(children[0]);
	for (size_t i = 1; i + 1 < children.size(); i += 2)
		expression = { Expression::Kind::Binary, std::string(children[i].Text()), nullptr, { std::move(expression), expressionOf(children[i + 1]) } };
	return expression;
}

Expression typeOperationOf(const SyntaxNode& node) {
	const auto children = node.Children();
	const bool isCast = node.Is("type_cast_expression");
	Expression expression{ isCast ? Expression::Kind::As : Expression::Kind::Is, children[1].Child("type").TextOnOneLine(), nullptr, { expressionOf(children[0]) } };
	const bool isNegated = !isCast && children[1].Child("is_operator").Has("!");
	return isNegated ? Expression{ Expression::Kind::Unary, "!", nullptr, { std::move(expression) } } : expression;
}

}  // namespace

Expression nameOf(std::string_view name) {
	return { Expression::Kind::Name, std::string(name) };
}

Expression memberOf(Expression owner, const std::string& name) {
	return { Expression::Kind::Member, name, nullptr, { std::move(owner) } };
}

Expression callOf(Expression callee, const SyntaxNode& arguments) {
	Expression call{ Expression::Kind::Call, "", nullptr, { std::move(callee) } };
	for (const auto& argument : arguments ? arguments.Children() : std::vector<SyntaxNode>{}) {
		if (argument.Is("(") || argument.Is(",") || argument.Is(")"))
			continue;
		const auto label = argument.Is("named_argument") ? argument.Child("label") : SyntaxNode{};
		call.argumentNames.emplace_back(label ? label.Child("identifier").Text() : "");
		call.parts.push_back(expressionOf(label ? argument.Children().back() : argument));
	}
	return call;
}

std::optional<std::string> plainStringIn(const SyntaxNode& node) {
	std::string text;
	for (const auto& literal : node.Children()) {
		if (!literal.Is("string_literal_single_quotes") && !literal.Is("string_literal_double_quotes"))
			return std::nullopt;
		const auto literalText = literal.Text().substr(1, literal.Text().size() - 2);
		if (literalText.find_first_of("\\$'\"\n") != std::string_view::npos)
			return std::nullopt;
		text += literalText;
	}
	return node.Is("string_literal") ? std::optional(text) : std::nullopt;
}

Expression expressionOf(const SyntaxNode& node) {
	const auto kind = node.Kind();
	if (kind == "identifier" || kind == "this" || kind == "super")
		return nameOf(node.Text());
	if (kind == "null_literal")
		return constantOf(nullptr);
	if (kind == "true" || kind == "false")
		return constantOf(kind == "true");
	if (kind == "decimal_integer_literal" || kind == "hex_integer_literal" || kind == "decimal_floating_point_literal")
		return numberOf(node);
	if (kind == "string_literal") {
		const auto text = plainStringIn(node);
		return text ? constantOf(*text) : Expression{};
	}
	if (kind == "parenthesized_expression")
		return expressionOf(node.Children()[1]);
	if (kind == "member_expression")
		return memberOf(expressionOf(node.Field("object")), std::string(node.Field("property").Text()));
	if (kind == "static_member_shorthand")
		return { Expression::Kind::Shorthand, std::string(node.Children()[1].Text()) };
	if (kind == "instantiation_expression")
		return expressionOf(node.Field("function"));
	if (kind == "call_expression")
		return callOf(expressionOf(node.Field("function")), node.Field("arguments"));
	if (kind == "constructor_invocation" || kind == "const_object_expression" || kind == "new_expression")
		return constructorCallOf(node);
	if (kind == "list_literal")
		return listOf(node);
	if (kind == "index_expression")
		return { Expression::Kind::Element, "", nullptr, { expressionOf(node.Field("object")), expressionOf(node.Field("index")) } };
	if (kind == "null_assertion_expression")
		return { Expression::Kind::NullCheck, "", nullptr, { expressionOf(node.Field("value")) } };
	if (kind == "type_test_expression" || kind == "type_cast_expression")
		return typeOperationOf(node);
	if (kind == "conditional_expression")
		return { Expression::Kind::Conditional, "", nullptr, { expressionOf(node.Children()[0]), expressionOf(node.Field("consequence")), expressionOf(node.Field("alternative")) } };
	if (kind == "unary_expression") {
		const auto symbol = node.Field("operator");
		return symbol && !symbol.Is("increment_operator") ? Expression{ Expression::Kind::Unary, std::string(symbol.Text()), nullptr, { expressionOf(node.Children()[1]) } } : Expression{};
	}
	static const std::set<std::string_view> binaryKinds{ "if_null_expression", "logical_or_expression", "logical_and_expression", "equality_expression", "relational_expression",
		"bitwise_or_expression", "bitwise_xor_expression", "bitwise_and_expression", "shift_expression", "additive_expression", "multiplicative_expression" };
	return binaryKinds.contains(kind) ? binaryOf(node) : Expression{};
}

namespace {

std::vector<Statement> blockOf(const SyntaxNode& block);

std::vector<Statement> statementOf(const SyntaxNode& node) {
	const auto kind = node.Kind();
	const auto children = node.Children();
	if (kind == "block")
		return blockOf(node);
	if (kind == "assert_statement")
		return {};
	if (kind == "if_statement" && !node.Has("case")) {
		const auto alternative = node.Field("alternative");
		return { { Statement::Kind::If, "", expressionOf(node.Field("condition")), statementOf(node.Field("consequence")), alternative ? statementOf(alternative) : std::vector<Statement>{} } };
	}
	if (kind == "return_statement")
		return { { Statement::Kind::Return, "", children.size() > 2 ? std::optional(expressionOf(children[1])) : std::nullopt } };
	if (kind == "expression_statement" && children[0].Is("throw_expression"))
		return { { Statement::Kind::Throw } };
	if (kind == "expression_statement")
		return { { Statement::Kind::Evaluation, "", expressionOf(children[0]) } };
	if (kind == "local_variable_declaration" && children[0].Is("initialized_variable_declaration") && children[0].Field("value") && !children[0].Has("initialized_identifier"))
		return { { Statement::Kind::Local, std::string(children[0].Field("name").Text()), expressionOf(children[0].Field("value")) } };
	return { Statement{} };
}

std::vector<Statement> blockOf(const SyntaxNode& block) {
	std::vector<Statement> statements;
	for (const auto& child : block.Children()) {
		if (child.Is("{") || child.Is("}"))
			continue;
		std::ranges::move(statementOf(child), std::back_inserter(statements));
		if (!statements.empty() && statements.back().kind == Statement::Kind::Unsupported)
			break;
	}
	return statements;
}

}  // namespace

std::optional<std::vector<Statement>> statementsOf(const SyntaxNode& functionBody) {
	const auto children = functionBody.Children();
	if (children[0].Is("block"))
		return blockOf(children[0]);
	if (children[0].Is("=>"))
		return std::vector<Statement>{ { Statement::Kind::Return, "", expressionOf(children[1]) } };
	return std::nullopt;
}

}  // namespace source
