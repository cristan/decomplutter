#include "pch.h"
#include "DartExpression.h"
#include <algorithm>
#include <cctype>

std::string operandText(const Expression& operand, int precedence) {
	return operand.precedence >= precedence ? operand.text : "(" + operand.text + ")";
}

Expression literal(std::string text) {
	const int precedence = text.starts_with('-') ? kPrefixPrecedence : kPrimaryPrecedence;
	return { std::move(text), precedence };
}

std::string fromFirstLetter(const std::string& name) {
	return { std::ranges::find_if(name, [](unsigned char ch) { return std::isalpha(ch); }), name.end() };
}

std::string newObjectName(const std::string& className) {
	auto name = fromFirstLetter(className);
	name[0] = (char)std::toupper((unsigned char)name[0]);
	return "new" + name;
}
