#include "pch.h"
#include "DartExpression.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "DartTypes.h"
#include "DartLiterals.h"
#include "Util.h"
#include "VarValue.h"
#include <algorithm>
#include <cctype>

DartText operandText(const Expression& operand, int precedence) {
	return operand.precedence >= precedence ? operand.text.AsOperand(precedence) : "(" + operand.text + ")";
}

Expression literal(std::string text) {
	const int precedence = text.starts_with('-') ? kPrefixPrecedence : kPrimaryPrecedence;
	const bool isBool = text == "true" || text == "false";
	return { .text = std::move(text), .precedence = precedence, .isBool = isBool };
}

Expression variableRead(std::string name) {
	return Expression{ DartText::Variable(std::move(name)), kPrimaryPrecedence };
}

Condition conditionThat(const Expression& value) {
	const bool hasOpposite = value.opposite != DartText();
	return { value.text, hasOpposite ? value.opposite : "!" + operandText(value, kPrefixPrecedence), value.precedence, hasOpposite ? value.precedenceOfOpposite : kPrefixPrecedence, {}, value.typeTest };
}

Expression valueOf(const Condition& condition) {
	return { .text = condition.text, .precedence = condition.precedence, .opposite = condition.opposite, .precedenceOfOpposite = condition.precedenceOfOpposite, .isBool = true, .typeTest = condition.typeTest };
}

Condition eitherOf(const Condition& first, const Condition& second) {
	const auto operands = [](const Condition& condition, int precedence) { return operandText({ condition.text, condition.precedence }, precedence); };
	const auto negatedFirst = first.Negated();
	const auto negatedSecond = second.Negated();
	return { operands(first, kLogicalOrPrecedence) + " || " + operands(second, kLogicalOrPrecedence).AsConditional(),
		operands(negatedFirst, kLogicalAndPrecedence) + " && " + operands(negatedSecond, kLogicalAndPrecedence).AsConditional(), kLogicalOrPrecedence, kLogicalAndPrecedence };
}

Condition Condition::Negated() const {
	Condition negated{ opposite, text, precedenceOfOpposite, precedence, comparedToNull, typeTest };
	if (negated.typeTest)
		negated.typeTest->holdsForType = !negated.typeTest->holdsForType;
	if (negated.comparedToNull)
		negated.comparedToNull->holdsForNull = !negated.comparedToNull->holdsForNull;
	return negated;
}

Condition isInstanceOf(const DartText& operand, const SsaValue* value, const DartText& type) {
	return { operand + " is " + type, operand + " is! " + type, kRelationalPrecedence, kRelationalPrecedence, {}, TypeTest{ value, type, true } };
}

Condition comparisonToNull(const Expression& operand, const SsaValue* value, bool holdsForNull) {
	auto condition = comparison(operandText(operand, kEqualityPrecedence + 1), holdsForNull ? "==" : "!=", "null");
	condition.comparedToNull = { operand, value, holdsForNull };
	return condition;
}

std::optional<Expression> choiceForNull(const Condition::NullComparison& comparison, const Expression& whereTrue, const Expression& whereFalse) {
	const auto& [operand, value, holdsForNull] = comparison;
	const auto& whereNull = holdsForNull ? whereTrue : whereFalse;
	const auto& whereNotNull = holdsForNull ? whereFalse : whereTrue;
	const bool givesNull = whereNull.text == DartText("null");
	const auto afterValue = whereNotNull.text.AfterDartOf(value);
	if (afterValue == DartText() && operand.behindGetter && std::ranges::find(operand.behindGetter->fallbackReads, whereNull.text) != operand.behindGetter->fallbackReads.end())
		return Expression{ operand.behindGetter->call, kPrimaryPrecedence };
	if (afterValue == DartText())
		return givesNull ? operand : Expression{ .text = operandText(operand, kIfNullPrecedence) + " ?? " + operandText(whereNull, kIfNullPrecedence).AsConditional(), .precedence = kIfNullPrecedence, .isBool = operand.isBool && whereNull.isBool };
	const bool readsMember = afterValue && whereNotNull.precedence == kPrimaryPrecedence && (afterValue->WithoutPrefix(".") || afterValue->WithoutPrefix("["));
	return givesNull && readsMember ? std::optional(Expression{ operandText(operand, kPrimaryPrecedence) + "?" + afterValue->AsConditional(), kPrimaryPrecedence }) : std::nullopt;
}

Expression choice(const Condition& condition, const Expression& whereTrue, const Expression& whereFalse) {
	if (condition.comparedToNull)
		if (auto written = choiceForNull(*condition.comparedToNull, whereTrue, whereFalse))
			return std::move(*written);
	const DartText alwaysTrue = "true", alwaysFalse = "false";
	if (whereTrue.text == alwaysTrue && whereFalse.text == alwaysFalse)
		return valueOf(condition);
	if (whereTrue.text == alwaysFalse && whereFalse.text == alwaysTrue)
		return valueOf(condition.Negated());
	if (whereTrue.text == alwaysTrue && whereFalse.isBool)
		return valueOf(eitherOf(condition, conditionThat(whereFalse)));
	if (whereTrue.text == alwaysFalse && whereFalse.isBool)
		return valueOf(eitherOf(condition, conditionThat(whereFalse).Negated()).Negated());
	if (whereFalse.text == alwaysTrue && whereTrue.isBool)
		return valueOf(eitherOf(condition.Negated(), conditionThat(whereTrue)));
	if (whereFalse.text == alwaysFalse && whereTrue.isBool)
		return valueOf(eitherOf(condition.Negated(), conditionThat(whereTrue).Negated()).Negated());
	return { operandText(valueOf(condition), kIfNullPrecedence) + " ? " + whereTrue.text.AsConditional() + " : " + whereFalse.text.AsConditional(), kConditionalPrecedence };
}

Condition comparison(const DartText& lhs, const std::string& op, const DartText& rhs) {
	static const std::unordered_map<std::string, std::string> opposite{
		{ "==", "!=" }, { "!=", "==" }, { "<", ">=" }, { ">=", "<" }, { ">", "<=" }, { "<=", ">" } };
	return { lhs + " " + op + " " + rhs, lhs + " " + opposite.at(op) + " " + rhs };
}

void Consumed::add(const ReturnValueRender& render) {
	if (render.argNumber)
		argNumbers.insert(*render.argNumber);
	else if (render.kind == ReturnValueKind::Param)
		(render.text == "this" ? readsThis : readsNamedParameterOrCapturedVariable) = true;
}

std::optional<std::string> TypeArgumentsText(const VarValue& typeArguments, size_t count, const ClassNameWriter& writeClassName, Consumed& consumed, size_t first,
	const DartTypeScope& scope) {
	if (typeArguments.RawTypeId() == dart::kNullCid) {
		std::string text = "<dynamic";
		for (size_t i = 1; i < count; ++i)
			text += ", dynamic";
		return text + ">";
	}
	if (typeArguments.RawTypeId() != dart::kTypeArgumentsCid)
		return std::nullopt;
	const auto& allTypes = static_cast<const VarTypeArgument&>(typeArguments).typeArgs;
	if (allTypes.Length() < first + count)
		return std::nullopt;
	const auto types = allTypes.Sublist(first, count);
	auto scopeWithClassNames = scope;
	scopeWithClassNames.className = [&](const DartClass& cls) { return writeClassName(cls, consumed); };
	return types.ToDartSyntax(scopeWithClassNames);
}

std::optional<std::string> TypeArgumentsText(dart::TypeArgumentsPtr typeArguments, size_t count, DartTypeDb& typeDb, const ClassNameWriter& writeClassName, Consumed& consumed, size_t first,
	const DartTypeScope& scope) {
	return typeArguments == dart::TypeArguments::null() ? TypeArgumentsText(VarNull(), count, writeClassName, consumed)
		: TypeArgumentsText(VarTypeArgument(*typeDb.FindOrAdd(typeArguments)), count, writeClassName, consumed, first, scope);
}

Expression resultOf(const DartCall& call) {
	return call.condition && call.condition->text == call.text ? valueOf(*call.condition) : Expression{ call.text, call.precedence };
}

DartText withResultVariable(const DartCall& call) {
	return call.resultVariable ? "final " + *call.resultVariable + " = " + call.text : call.text;
}

std::string fromFirstLetter(const std::string& name) {
	return { std::ranges::find_if(name, [](unsigned char ch) { return std::isalpha(ch); }), name.end() };
}

std::string capitalized(std::string name) {
	name[0] = (char)std::toupper((unsigned char)name[0]);
	return name;
}

std::string newObjectName(const std::string& className) {
	return "new" + capitalized(fromFirstLetter(className));
}

const std::map<std::string, Operator> kOperators = {
	{ "[]", { kPrimaryPrecedence, "element" } }, { "[]=", { kAssignmentPrecedence, "assigned", 2 } },
	{ "==", { kEqualityPrecedence, "equals" } },
	{ "<", { kRelationalPrecedence, "isLess" } }, { "<=", { kRelationalPrecedence, "isAtMost" } },
	{ ">", { kRelationalPrecedence, "isGreater" } }, { ">=", { kRelationalPrecedence, "isAtLeast" } },
	{ "|", { kBitwiseOrPrecedence, "or" } }, { "^", { kBitwiseXorPrecedence, "xor" } }, { "&", { kBitwiseAndPrecedence, "and" } },
	{ "<<", { kShiftPrecedence, "shift" } }, { ">>", { kShiftPrecedence, "shift" } }, { ">>>", { kShiftPrecedence, "shift" } },
	{ "+", { kAdditivePrecedence, "plus" } }, { "-", { kAdditivePrecedence, "minus" } },
	{ "*", { kMultiplicativePrecedence, "times" } }, { "/", { kMultiplicativePrecedence, "divide" } },
	{ "~/", { kMultiplicativePrecedence, "divide" } }, { "%", { kMultiplicativePrecedence, "modulo" } },
};

int callPrecedence(const std::string& calleeName) {
	const auto known = kOperators.find(calleeName);
	return known != kOperators.end() ? known->second.precedence : kPrimaryPrecedence;
}

// Such as `contentType` for `Content-Type`, or `httpProxy` for `HTTP_PROXY`.
static std::string inCamelCase(const std::string& text) {
	const auto isSeparator = [](unsigned char ch) { return ch < 0x80 && !std::isalnum(ch); };
	const auto toLower = [](unsigned char ch) { return (char)std::tolower(ch); };
	std::string name;
	for (auto start = std::ranges::find_if_not(text, isSeparator); start != text.end();) {
		const auto end = std::find_if(start, text.end(), isSeparator);
		std::string word(start, end);
		if (std::ranges::none_of(word, [](unsigned char ch) { return std::islower(ch); }))
			std::ranges::transform(word, word.begin(), toLower);
		word[0] = name.empty() ? toLower(word[0]) : (char)std::toupper((unsigned char)word[0]);
		name += word;
		start = std::find_if_not(end, text.end(), isSeparator);
	}
	return name;
}

std::string callResultName(const std::string& calleeName, const VarValue* firstArgument) {
	const auto known = kOperators.find(calleeName);
	if (calleeName == "[]") {
		const auto name = firstArgument != nullptr && firstArgument->RawTypeId() == dart::kStringCid ? inCamelCase(static_cast<const VarString*>(firstArgument)->str) : "";
		return Util::IsDartIdentifier(name) && !Util::IsKeyword(name) ? name : known->second.resultNamePrefix;
	}
	return (known != kOperators.end() ? known->second.resultNamePrefix : fromFirstLetter(calleeName)) + "Result";
}

std::string callResultName(DartFunction& callee, const VarValue* firstArgument) {
	if (!callee.HasFunctionObject())
		return callResultName(callee.NameFromAddress());
	const auto& func = dart::Function::Handle(callee.Ptr());
	if (func.IsFactory()) {
		const auto* publicFactory = callee.Class().PublicFactoryFor(callee.ConstructorName());
		return newObjectName((publicFactory != nullptr ? *publicFactory->cls : callee.Class()).Name());
	}
	const auto member = func.is_extension_member() ? extensionMember(callee.Name()) : std::nullopt;
	return callResultName(member ? member->name : callee.Name(), firstArgument);
}

std::string takeName(const std::string& name, std::set<std::string>& takenNames) {
	const auto separator = std::isdigit((unsigned char)name.back()) ? "_" : "";
	auto taken = name;
	for (int number = 2; !takenNames.insert(taken).second; ++number)
		taken = name + separator + std::to_string(number);
	return taken;
}
