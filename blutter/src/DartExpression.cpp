#include "pch.h"
#include "DartExpression.h"
#include "DartTypes.h"
#include "VarValue.h"
#include <algorithm>
#include <cctype>

std::string operandText(const Expression& operand, int precedence) {
	return operand.precedence >= precedence ? operand.text : "(" + operand.text + ")";
}

Expression literal(std::string text) {
	const int precedence = text.starts_with('-') ? kPrefixPrecedence : kPrimaryPrecedence;
	return { std::move(text), precedence };
}

std::optional<std::string> TypeArgumentsText(const VarValue& typeArguments, size_t count, Consumed& consumed) {
	if (typeArguments.RawTypeId() == dart::kNullCid) {
		std::string text = "<dynamic";
		for (size_t i = 1; i < count; ++i)
			text += ", dynamic";
		return text + ">";
	}
	if (typeArguments.RawTypeId() != dart::kTypeArgumentsCid)
		return std::nullopt;
	const auto& types = static_cast<const VarTypeArgument&>(typeArguments).typeArgs;
	consumed.namedClasses.merge(types.NamedClasses());
	return types.ToDartSyntax(DartTypeScope{});
}

std::string fromFirstLetter(const std::string& name) {
	return { std::ranges::find_if(name, [](unsigned char ch) { return std::isalpha(ch); }), name.end() };
}

std::string newObjectName(const std::string& className) {
	auto name = fromFirstLetter(className);
	name[0] = (char)std::toupper((unsigned char)name[0]);
	return "new" + name;
}
